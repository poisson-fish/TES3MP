"""Shared helper utilities for active TES3MP native desktop playtest captures."""

from __future__ import annotations

from dataclasses import dataclass
import heapq
import json
from pathlib import Path
import selectors
import socket
import struct
import threading
import time


PROFILES = ("direct", "jitter", "loss", "stall")


def record_id(name: str) -> int:
    value = 14695981039346656037
    for byte in name.lower().encode("ascii"):
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return value


def sub(tag: bytes, value: bytes) -> bytes:
    return tag + struct.pack("<I", len(value)) + value


_record_cache: dict[Path, list] = {}


def records(path: Path) -> list[dict]:
    if not path.exists():
        _record_cache.pop(path, None)
        return []
    stat = path.stat()
    identity = (stat.st_dev, stat.st_ino)
    cached = _record_cache.get(path)
    if cached is None or cached[0] != identity or stat.st_size < cached[1]:
        cached = [identity, 0, []]
        _record_cache[path] = cached
    with path.open("rb") as stream:
        stream.seek(cached[1])
        data = stream.read()
    end = data.rfind(b"\n") + 1
    if end:
        cached[2].extend(json.loads(line) for line in data[:end].splitlines())
        cached[1] += end
    return cached[2]


class Evidence:
    """Read each flushed JSONL event once without rescanning large capture traces."""

    def __init__(self, paths: dict[str, Path]):
        self.paths = paths
        self.offsets = dict.fromkeys(paths, 0)
        self.events: dict[str, dict[str, list[dict]]] = {role: {} for role in paths}

    def rows(self, role: str, event: str) -> list[dict]:
        path = self.paths[role]
        if path.exists():
            with path.open("rb") as stream:
                stream.seek(self.offsets[role])
                data = stream.read()
            complete = data.rfind(b"\n") + 1
            for line in data[:complete].splitlines():
                row = json.loads(line)
                self.events[role].setdefault(row.get("event"), []).append(row)
            self.offsets[role] += complete
        return self.events[role].get(event, [])


@dataclass
class RelayStats:
    received: int = 0
    delivered: int = 0
    dropped: int = 0
    delayed: int = 0
    socket_resets: int = 0


class ImpairmentSchedule:
    def __init__(self, profile: str):
        if profile not in PROFILES:
            raise ValueError(f"unknown capture impairment profile: {profile}")
        self.profile = profile
        self.sequence = {"client_to_server": 0, "server_to_client": 0}
        self.stall_until = {"client_to_server": 0.0, "server_to_client": 0.0}

    def delivery(self, direction: str, now: float) -> float | None:
        self.sequence[direction] += 1
        sequence = self.sequence[direction]
        if self.profile == "loss" and sequence % 20 == 0:
            return None
        if self.profile == "jitter":
            return now + (0.045 if sequence % 2 else 0.005)
        if self.profile == "stall":
            if sequence == 40:
                self.stall_until[direction] = now + 0.250
            return max(now + 0.005, self.stall_until[direction])
        return now


class NavigationImpairment:
    def __init__(self):
        self.sequence: dict[str, int] = {}

    def delivery(self, direction: str, now: float) -> float | None:
        n = self.sequence.get(direction, 0) + 1
        self.sequence[direction] = n
        if n % 10 == 0:
            return None
        return now + 0.1 + (n % 5 - 2) * 0.0125 + (0.125 if n % 23 == 0 else 0)


class UdpImpairmentRelay:
    """Small bounded one-server UDP relay with one backend socket per client."""

    MAXIMUM_CLIENTS = 8
    MAXIMUM_PENDING = 4096
    CLIENT_IDLE_SECONDS = 30

    def __init__(self, listen_port: int, server_port: int, profile: str):
        self.listen_port = listen_port
        self.server = ("127.0.0.1", server_port)
        self.schedule = ImpairmentSchedule(profile)
        self.stats = RelayStats()
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._error: BaseException | None = None

    def start(self) -> None:
        self._thread = threading.Thread(target=self._run, name="tes3mp-udp-relay", daemon=True)
        self._thread.start()

    def stop(self) -> RelayStats:
        self._stop.set()
        if self._thread:
            self._thread.join(timeout=5)
            if self._thread.is_alive():
                raise RuntimeError("UDP impairment relay did not stop")
        if self._error:
            raise RuntimeError(f"UDP impairment relay failed: {self._error}")
        return self.stats

    def _run(self) -> None:
        selector = selectors.DefaultSelector()
        listener = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        listener.bind(("127.0.0.1", self.listen_port))
        listener.setblocking(False)
        selector.register(listener, selectors.EVENT_READ, None)
        clients: dict[tuple[str, int], socket.socket] = {}
        last_client_packet: dict[tuple[str, int], float] = {}
        pending: list[tuple[float, int, socket.socket, bytes, tuple[str, int] | None]] = []
        serial = 0
        try:
            while not self._stop.is_set():
                now = time.monotonic()
                expired = {
                    address
                    for address, seen in last_client_packet.items()
                    if now - seen >= self.CLIENT_IDLE_SECONDS
                }
                if expired:
                    retired = {clients[address] for address in expired}
                    retained = [
                        entry for entry in pending if entry[2] not in retired and entry[4] not in expired
                    ]
                    self.stats.dropped += len(pending) - len(retained)
                    pending = retained
                    heapq.heapify(pending)
                    for address in expired:
                        backend = clients.pop(address)
                        selector.unregister(backend)
                        backend.close()
                        del last_client_packet[address]
                while pending and pending[0][0] <= now:
                    _, _, target, payload, address = heapq.heappop(pending)
                    target.send(payload) if address is None else target.sendto(payload, address)
                    self.stats.delivered += 1
                timeout = min(0.02, max(0.0, pending[0][0] - now)) if pending else 0.02
                for key, _ in selector.select(timeout):
                    try:
                        payload, address = key.fileobj.recvfrom(65535)
                    except ConnectionResetError:
                        self.stats.socket_resets += 1
                        continue
                    self.stats.received += 1
                    if key.data is None:
                        backend = clients.get(address)
                        if backend is None:
                            if len(clients) >= self.MAXIMUM_CLIENTS:
                                self.stats.dropped += 1
                                continue
                            backend = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                            backend.connect(self.server)
                            backend.setblocking(False)
                            clients[address] = backend
                            selector.register(backend, selectors.EVENT_READ, address)
                        last_client_packet[address] = now
                        target, destination, direction = backend, None, "client_to_server"
                    else:
                        target, destination, direction = listener, key.data, "server_to_client"
                    delivery = self.schedule.delivery(direction, time.monotonic())
                    if delivery is None or len(pending) >= self.MAXIMUM_PENDING:
                        self.stats.dropped += 1
                    else:
                        serial += 1
                        heapq.heappush(pending, (delivery, serial, target, payload, destination))
                        if delivery > time.monotonic() + 0.001:
                            self.stats.delayed += 1
        except BaseException as error:
            self._error = error
        finally:
            selector.close()
            listener.close()
            for backend in clients.values():
                backend.close()


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]
