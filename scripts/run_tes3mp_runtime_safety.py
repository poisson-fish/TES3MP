#!/usr/bin/env python3
"""Run the owner-approved TES3MP sanitizer, race, and fuzz smoke profiles."""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
from typing import Any


ROOT = pathlib.Path(__file__).resolve().parents[1]
SOURCE_DIR = ROOT / "components" / "tes3mp"
CORPUS_DIR = SOURCE_DIR / "tests" / "fuzz" / "corpus" / "spatial_round_trip"
PROTOCOL_FRAME_CORPUS_DIR = SOURCE_DIR / "tests" / "fuzz" / "corpus" / "protocol_frame"
PROTOCOL_HANDSHAKE_CORPUS_DIR = SOURCE_DIR / "tests" / "fuzz" / "corpus" / "protocol_handshake"
PROTOCOL_AUTHENTICATION_CORPUS_DIR = SOURCE_DIR / "tests" / "fuzz" / "corpus" / "protocol_authentication"
PROTOCOL_EXCHANGE_CORPUS_DIR = SOURCE_DIR / "tests" / "fuzz" / "corpus" / "protocol_exchange"
PROTOCOL_POSE_CORPUS_DIR = SOURCE_DIR / "tests" / "fuzz" / "corpus" / "protocol_pose"
CHARACTER_CREATION_CORPUS_DIR = SOURCE_DIR / "tests" / "fuzz" / "corpus" / "character_creation_protocol"
PROFILES = {
    "asan-ubsan": {
        "preset": "tes3mp-safety-asan-ubsan",
        "build_dir": ROOT / "build" / "tes3mp-safety-asan-ubsan",
        "sanitizers": ["AddressSanitizer", "UndefinedBehaviorSanitizer"],
    },
    "tsan": {
        "preset": "tes3mp-safety-tsan",
        "build_dir": ROOT / "build" / "tes3mp-safety-tsan",
        "sanitizers": ["ThreadSanitizer"],
    },
}
CONTRACT_EXECUTABLES = (
    "tes3mp_protocol_tests",
    "tes3mp_transport_tests",
    "tes3mp_server_core_tests",
    "tes3mp_client_session_tests",
    "tes3mp_server_app_tests",
    "openmw_tes3mp_adapter_tests",
)
ASAN_UBSAN_ENVIRONMENT = {
    "ASAN_OPTIONS": "halt_on_error=1:detect_leaks=1:detect_container_overflow=1",
    "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
}
TSAN_ENVIRONMENT = {"TSAN_OPTIONS": "halt_on_error=1"}
MAX_CORPUS_FILES = 64
MAX_CORPUS_FILE_BYTES = 256
MAX_SPATIAL_SNAPSHOT_BYTES = 109
MAX_PROTOCOL_FRAME_BYTES = 12 + 64 * 1024
TES3MP_SESSION_CONTROL_MAX_BYTES = 4 * 1024
TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES = 64 * 1024
TES3MP_PRESENTATION_SAMPLE_MAX_BYTES = 1024
DECODER_REGISTRY = {
    "decodeSpatialEntitySnapshot": {
        "target": "tes3mp_spatial_round_trip_fuzz",
        "source": "tests/fuzz/spatial_round_trip_fuzz.cpp",
        "corpus": "spatial_round_trip",
        "valid_seed": None,
    },
    "decodeProtocolFrame": {
        "target": "tes3mp_protocol_frame_fuzz",
        "source": "tests/fuzz/protocol_frame_fuzz.cpp",
        "corpus": "protocol_frame",
        "valid_seed": {
            "name": "valid-client-hello-frame",
            "sha256": "0e3d0c8071af2aa775c5cf9014c6804e1db4589d887e3f05a2742c2dd4b0b2de",
        },
    },
    "decodeClientHello": {
        "target": "tes3mp_protocol_handshake_fuzz",
        "source": "tests/fuzz/protocol_handshake_fuzz.cpp",
        "corpus": "protocol_handshake",
        "valid_seed": {
            "name": "valid-client-hello",
            "sha256": "42d2abfeec34a81b288f7c9b301e33435b768703d3d82996e19ce97f3a6a87fd",
        },
    },
    "decodeServerHello": {
        "target": "tes3mp_protocol_handshake_fuzz",
        "source": "tests/fuzz/protocol_handshake_fuzz.cpp",
        "corpus": "protocol_handshake",
        "valid_seed": {
            "name": "valid-server-hello",
            "sha256": "8f9cdd2d159f17db6fc0d7a722a333d512ce9ab56fa6d3d13c7a09dfe18cd6f1",
        },
    },
    "decodeSessionRejected": {
        "target": "tes3mp_protocol_handshake_fuzz",
        "source": "tests/fuzz/protocol_handshake_fuzz.cpp",
        "corpus": "protocol_handshake",
        "valid_seed": {
            "name": "valid-session-rejected",
            "sha256": "97ff29f62842356e8bb826b341b44c568d66e10eb1a28dce328d9a32b03d34b4",
        },
    },
    "decodeAuthenticationRequest": {
        "target": "tes3mp_protocol_authentication_fuzz",
        "source": "tests/fuzz/protocol_authentication_fuzz.cpp",
        "corpus": "protocol_authentication",
        "valid_seed": {
            "name": "valid-join-password",
            "sha256": "d32fd37b84c47b2d185b49256f4cb955feb0cf5e7b62d42f7fba7a411fe2b67d",
        },
    },
    "decodeAuthenticationAccepted": {
        "target": "tes3mp_protocol_authentication_fuzz",
        "source": "tests/fuzz/protocol_authentication_fuzz.cpp",
        "corpus": "protocol_authentication",
        "valid_seed": {
            "name": "valid-authentication-accepted",
            "sha256": "16dede00bcaab2bf21d3d867ef3800a978bbbbb21e3e73592eda05004083e424",
        },
    },
    "decodeAuthenticationRejected": {
        "target": "tes3mp_protocol_authentication_fuzz",
        "source": "tests/fuzz/protocol_authentication_fuzz.cpp",
        "corpus": "protocol_authentication",
        "valid_seed": {
            "name": "valid-authentication-rejected",
            "sha256": "6ab4eb26667d146652b0761b98159319c4b9f8b00cde151e257c7a7960e91147",
        },
    },
    "decodeReliableOperation": {
        "target": "tes3mp_protocol_exchange_fuzz",
        "source": "tests/fuzz/protocol_exchange_fuzz.cpp",
        "corpus": "protocol_exchange",
        "valid_seed": {
            "name": "valid-reliable-operation",
            "sha256": "e3e1cfae20ed8332b85d724b3ffbc2bbf1fb008910f17a29f96227f670c41bec",
        },
    },
    "decodeLatestWinsSnapshot": {
        "target": "tes3mp_protocol_exchange_fuzz",
        "source": "tests/fuzz/protocol_exchange_fuzz.cpp",
        "corpus": "protocol_exchange",
        "valid_seed": {
            "name": "valid-latest-wins-snapshot",
            "sha256": "a1656424143ddebc41057252a42eef6523d12adec87cf1ab3ebe13428f3a4751",
        },
    },
    "decodeReliableObservationBatch": {
        "target": "tes3mp_protocol_exchange_fuzz",
        "source": "tests/fuzz/protocol_exchange_fuzz.cpp",
        "corpus": "protocol_exchange",
        "valid_seed": {
            "name": "valid-reliable-observation-batch",
            "sha256": "477de2bf6b7e6a035b4618e0bb9e46e802544f90dbc1497317304b15b79e18cd",
        },
    },
    "decodeReliableInterestBaseline": {
        "target": "tes3mp_protocol_exchange_fuzz",
        "source": "tests/fuzz/protocol_exchange_fuzz.cpp",
        "corpus": "protocol_exchange",
        "valid_seed": {
            "name": "valid-reliable-interest-baseline",
            "sha256": "a14784ace390365d998499c8031e3540829040a2121a619265d6df6b4fc50b28",
        },
    },
    "decodeSessionResyncRequest": {
        "target": "tes3mp_protocol_exchange_fuzz",
        "source": "tests/fuzz/protocol_exchange_fuzz.cpp",
        "corpus": "protocol_exchange",
        "valid_seed": {
            "name": "valid-session-resync-request",
            "sha256": "aa4a0ca1e573c528c3594488ed9ce75f53fa8c865ba6705f6fb74406364206c8",
        },
    },
    "decodeClientVrPoseSample": {
        "target": "tes3mp_protocol_pose_fuzz",
        "source": "tests/fuzz/protocol_pose_fuzz.cpp",
        "corpus": "protocol_pose",
        "valid_seed": {
            "name": "valid-client-vr-pose",
            "sha256": "387571d01b29bc099eb2fa8bdf6571dd32557dae385857a1d851f3a5b12c4d88",
        },
    },
    "decodeServerVrPoseSnapshot": {
        "target": "tes3mp_protocol_pose_fuzz",
        "source": "tests/fuzz/protocol_pose_fuzz.cpp",
        "corpus": "protocol_pose",
        "valid_seed": {
            "name": "valid-server-vr-pose",
            "sha256": "a055a67fd7ece4aed70788529f53e42c667764edc5bf82cdc334c7ea1322d0e3",
        },
    },
    "decodeClientCharacterCreationCommand": {
        "target": "tes3mp_character_creation_protocol_fuzz",
        "source": "tests/fuzz/character_creation_protocol_fuzz.cpp",
        "corpus": "character_creation_protocol",
        "valid_seed": {
            "name": "valid-character-command",
            "sha256": "8bc8a56e96fbd20cfa24edbec538b2c36b72cbf2823c997f91aadd3983aa8c2d",
        },
    },
    "decodeReliableCharacterProfile": {
        "target": "tes3mp_character_creation_protocol_fuzz",
        "source": "tests/fuzz/character_creation_protocol_fuzz.cpp",
        "corpus": "character_creation_protocol",
        "valid_seed": {
            "name": "valid-character-profile",
            "sha256": "8a996547dfa4af2961cbd870b8f98979dd839760b23556faa676134fca75ba66",
        },
    },
}
CORPUS_DIRECTORIES = {
    "spatial_round_trip": CORPUS_DIR,
    "protocol_frame": PROTOCOL_FRAME_CORPUS_DIR,
    "protocol_handshake": PROTOCOL_HANDSHAKE_CORPUS_DIR,
    "protocol_authentication": PROTOCOL_AUTHENTICATION_CORPUS_DIR,
    "protocol_exchange": PROTOCOL_EXCHANGE_CORPUS_DIR,
    "protocol_pose": PROTOCOL_POSE_CORPUS_DIR,
    "character_creation_protocol": CHARACTER_CREATION_CORPUS_DIR,
}
EXPECTED_COMPILED_SOURCES = {
    "client_session/client_locomotion.cpp",
    "client_session/client_session.cpp",
    "client_session/client_session_runtime.cpp",
    "client_session/headless_client_session.cpp",
    "protocol/ambient_replication.cpp",
    "protocol/authentication.cpp",
    "protocol/character_creation_protocol.cpp",
    "protocol/combat_replication.cpp",
    "protocol/compact_wire.cpp",
    "protocol/content_identity.cpp",
    "protocol/interactive_object_replication.cpp",
    "protocol/inventory_replication.cpp",
    "protocol/magic_use.cpp",
    "protocol/melee_combat.cpp",
    "protocol/native_door.cpp",
    "protocol/personal_dialogue.cpp",
    "protocol/protocol_exchange.cpp",
    "protocol/protocol_frame.cpp",
    "protocol/protocol_handshake.cpp",
    "protocol/protocol_pose.cpp",
    "protocol/weather_replication.cpp",
    "protocol/world_time_replication.cpp",
    "server_core/authenticated_join.cpp",
    "server_core/canonical_checksum.cpp",
    "server_core/canonical_persistence.cpp",
    "server_core/canonical_publication.cpp",
    "server_core/canonical_resync.cpp",
    "server_core/canonical_state.cpp",
    "server_core/character_profile.cpp",
    "server_core/credential_crypto.cpp",
    "server_core/deterministic_random.cpp",
    "server_core/fixed_tick_scheduler.cpp",
    "server_core/observability.cpp",
    "server_core/player_identity.cpp",
    "server_core/server_authentication.cpp",
    "server_core/server_command_intake.cpp",
    "server_core/server_command_reducer.cpp",
    "server_core/server_lifecycle.cpp",
    "server_core/server_session.cpp",
    "server_core/world_state.cpp",
    "test_support/deterministic_harness.cpp",
    "test_support/fault_injecting_link.cpp",
    "test_support/in_memory_link.cpp",
    "test_support/in_memory_peer.cpp",
    "test_support/manual_clock.cpp",
    "test_support/recording_observability.cpp",
    "test_support/scripted_fake_client.cpp",
    "test_support/spatial_round_trip.cpp",
    "tests/authenticated_join_tests.cpp",
    "tests/canonical_persistence_tests.cpp",
    "tests/canonical_state_tests.cpp",
    "tests/character_creation_protocol_tests.cpp",
    "tests/character_profile_tests.cpp",
    "tests/client_locomotion_tests.cpp",
    "tests/combat_replication_tests.cpp",
    "tests/compact_wire_tests.cpp",
    "tests/deterministic_facilities_tests.cpp",
    "tests/deterministic_harness_tests.cpp",
    "tests/fault_injection_tests.cpp",
    "tests/headless_client_tests.cpp",
    "tests/interactive_object_replication_tests.cpp",
    "tests/inventory_replication_tests.cpp",
    "tests/melee_combat_tests.cpp",
    "tests/observability_tests.cpp",
    "tests/protocol_authentication_tests.cpp",
    "tests/protocol_envelope_tests.cpp",
    "tests/protocol_exchange_tests.cpp",
    "tests/protocol_frame_tests.cpp",
    "tests/protocol_handshake_tests.cpp",
    "tests/protocol_pose_tests.cpp",
    "tests/server_authentication_tests.cpp",
    "tests/server_command_intake_tests.cpp",
    "tests/server_command_reducer_tests.cpp",
    "tests/server_core_property_tests.cpp",
    "tests/server_core_safety_tests.cpp",
    "tests/server_lifecycle_tests.cpp",
    "tests/session_state_machine_tests.cpp",
    "tests/spatial_primitive_tests.cpp",
    "tests/strong_value_tests.cpp",
    "tests/test_main.cpp",
    "tests/transport_lifecycle_tests.cpp",
    "tests/transport_queue_tests.cpp",
    "tests/weather_replication_tests.cpp",
    "tests/world_state_tests.cpp",
    "tests/world_time_replication_tests.cpp",
    "transport/transport.cpp",
}


class RuntimeSafetyError(RuntimeError):
    pass


def find_tool(name: str, environment_name: str) -> str:
    configured = os.environ.get(environment_name)
    if configured:
        path = pathlib.Path(configured)
        if path.is_file():
            return str(path)
        raise RuntimeSafetyError(f"{environment_name} does not name a file: {configured}")
    resolved = shutil.which(name)
    if not resolved:
        raise RuntimeSafetyError(f"Required tool '{name}' is not on PATH (or set {environment_name}).")
    return resolved


def validate_request(profile: str, fuzz_seconds: int, host: str | None = None) -> None:
    if profile not in PROFILES:
        raise RuntimeSafetyError(f"Unknown runtime-safety profile: {profile}")
    if fuzz_seconds < 0:
        raise RuntimeSafetyError("Fuzz duration cannot be negative")
    if (host or platform.system()) != "Linux":
        raise RuntimeSafetyError("TES3MP runtime-safety profiles are supported only on Linux")
    if profile != "asan-ubsan" and fuzz_seconds:
        raise RuntimeSafetyError("Fuzzing is available only in the ASan+UBSan profile")


def profile_environment(profile: str, base: dict[str, str] | None = None) -> dict[str, str]:
    environment = dict(base if base is not None else os.environ)
    for name in ("ASAN_OPTIONS", "LSAN_OPTIONS", "TSAN_OPTIONS", "UBSAN_OPTIONS"):
        environment.pop(name, None)
    environment["CC"] = find_tool("clang-18", "TES3MP_CLANG")
    environment["CXX"] = find_tool("clang++-18", "TES3MP_CLANGXX")
    if profile == "asan-ubsan":
        environment.update(ASAN_UBSAN_ENVIRONMENT)
    else:
        environment.update(TSAN_ENVIRONMENT)
    return environment


def configure_command(cmake: str, profile: str) -> list[str]:
    return [cmake, "--preset", PROFILES[profile]["preset"], "--fresh"]


def build_command(cmake: str, profile: str) -> list[str]:
    return [cmake, "--build", "--preset", PROFILES[profile]["preset"], "--parallel", "4"]


def test_command(ctest: str, profile: str) -> list[str]:
    return [ctest, "--preset", PROFILES[profile]["preset"], "--output-on-failure"]


def executable_path(profile: str, name: str) -> pathlib.Path:
    return pathlib.Path(PROFILES[profile]["build_dir"]) / name


def verify_corpus() -> list[dict[str, Any]]:
    files = sorted(path for path in CORPUS_DIR.iterdir() if path.is_file())
    if not files or len(files) > MAX_CORPUS_FILES:
        raise RuntimeSafetyError(
            f"Spatial fuzz corpus must contain 1-{MAX_CORPUS_FILES} files, found {len(files)}"
        )
    records = []
    for path in files:
        size = path.stat().st_size
        if size > MAX_CORPUS_FILE_BYTES:
            raise RuntimeSafetyError(f"Fuzz seed exceeds {MAX_CORPUS_FILE_BYTES} bytes: {path}")
        records.append(
            {
                "path": str(path.relative_to(ROOT)).replace(os.sep, "/"),
                "bytes": size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            }
        )
    sizes = {record["bytes"] for record in records}
    if MAX_SPATIAL_SNAPSHOT_BYTES - 8 not in sizes or not any(
        size > MAX_SPATIAL_SNAPSHOT_BYTES for size in sizes
    ):
        raise RuntimeSafetyError("Spatial fuzz corpus must include exact interior-size and oversized seeds")
    return records


def verify_protocol_frame_corpus() -> list[dict[str, Any]]:
    files = sorted(path for path in PROTOCOL_FRAME_CORPUS_DIR.iterdir() if path.is_file())
    if not files or len(files) > MAX_CORPUS_FILES:
        raise RuntimeSafetyError(
            f"Protocol-frame fuzz corpus must contain 1-{MAX_CORPUS_FILES} files, found {len(files)}"
        )
    records = []
    for path in files:
        size = path.stat().st_size
        if size > MAX_CORPUS_FILE_BYTES:
            raise RuntimeSafetyError(
                f"Protocol-frame fuzz seed exceeds {MAX_CORPUS_FILE_BYTES} bytes: {path}"
            )
        records.append(
            {
                "path": str(path.relative_to(ROOT)).replace(os.sep, "/"),
                "bytes": size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            }
        )
    return records


def verify_protocol_handshake_corpus() -> list[dict[str, Any]]:
    files = sorted(path for path in PROTOCOL_HANDSHAKE_CORPUS_DIR.iterdir() if path.is_file())
    if not files or len(files) > MAX_CORPUS_FILES:
        raise RuntimeSafetyError(
            f"Protocol-handshake fuzz corpus must contain 1-{MAX_CORPUS_FILES} files, found {len(files)}"
        )
    records = []
    for path in files:
        size = path.stat().st_size
        if size > MAX_CORPUS_FILE_BYTES:
            raise RuntimeSafetyError(
                f"Protocol-handshake fuzz seed exceeds {MAX_CORPUS_FILE_BYTES} bytes: {path}"
            )
        records.append(
            {
                "path": str(path.relative_to(ROOT)).replace(os.sep, "/"),
                "bytes": size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            }
        )
    return records


def verify_protocol_authentication_corpus() -> list[dict[str, Any]]:
    files = sorted(path for path in PROTOCOL_AUTHENTICATION_CORPUS_DIR.iterdir() if path.is_file())
    if not files or len(files) > MAX_CORPUS_FILES:
        raise RuntimeSafetyError(
            f"Protocol-authentication fuzz corpus must contain 1-{MAX_CORPUS_FILES} files, found {len(files)}"
        )
    records = []
    for path in files:
        size = path.stat().st_size
        if size > MAX_CORPUS_FILE_BYTES:
            raise RuntimeSafetyError(
                f"Protocol-authentication fuzz seed exceeds {MAX_CORPUS_FILE_BYTES} bytes: {path}"
            )
        records.append(
            {
                "path": str(path.relative_to(ROOT)).replace(os.sep, "/"),
                "bytes": size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            }
        )
    return records


def verify_protocol_exchange_corpus() -> list[dict[str, Any]]:
    files = sorted(path for path in PROTOCOL_EXCHANGE_CORPUS_DIR.iterdir() if path.is_file())
    if not files or len(files) > MAX_CORPUS_FILES:
        raise RuntimeSafetyError(
            f"Protocol-exchange fuzz corpus must contain 1-{MAX_CORPUS_FILES} files, found {len(files)}"
        )
    records = []
    for path in files:
        size = path.stat().st_size
        if size > MAX_CORPUS_FILE_BYTES:
            raise RuntimeSafetyError(
                f"Protocol-exchange fuzz seed exceeds {MAX_CORPUS_FILE_BYTES} bytes: {path}"
            )
        records.append(
            {
                "path": str(path.relative_to(ROOT)).replace(os.sep, "/"),
                "bytes": size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            }
        )
    return records


def verify_protocol_pose_corpus() -> list[dict[str, Any]]:
    files = sorted(path for path in PROTOCOL_POSE_CORPUS_DIR.iterdir() if path.is_file())
    if not files or len(files) > MAX_CORPUS_FILES:
        raise RuntimeSafetyError(
            f"Protocol-pose fuzz corpus must contain 1-{MAX_CORPUS_FILES} files, found {len(files)}"
        )
    records = []
    for path in files:
        size = path.stat().st_size
        if size > MAX_CORPUS_FILE_BYTES:
            raise RuntimeSafetyError(
                f"Protocol-pose fuzz seed exceeds {MAX_CORPUS_FILE_BYTES} bytes: {path}"
            )
        records.append(
            {
                "path": str(path.relative_to(ROOT)).replace(os.sep, "/"),
                "bytes": size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            }
        )
    return records


def verify_character_creation_corpus() -> list[dict[str, Any]]:
    files = sorted(path for path in CHARACTER_CREATION_CORPUS_DIR.iterdir() if path.is_file())
    if not files or len(files) > MAX_CORPUS_FILES:
        raise RuntimeSafetyError(
            f"Character-creation fuzz corpus must contain 1-{MAX_CORPUS_FILES} files, found {len(files)}"
        )
    records = []
    for path in files:
        size = path.stat().st_size
        if size > TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES:
            raise RuntimeSafetyError(f"Character-creation fuzz seed exceeds protocol bounds: {path}")
        records.append(
            {
                "path": str(path.relative_to(ROOT)).replace(os.sep, "/"),
                "bytes": size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            }
        )
    return records


def verify_decoder_registry() -> list[dict[str, Any]]:
    records = []
    targets = set()
    for decoder, registration in sorted(DECODER_REGISTRY.items()):
        source = SOURCE_DIR / registration["source"]
        if not source.is_file() or f"{decoder}(" not in source.read_text(encoding="utf-8"):
            raise RuntimeSafetyError(f"Decoder {decoder} is not invoked by {registration['source']}")
        corpus_name = registration["corpus"]
        corpus_dir = CORPUS_DIRECTORIES.get(corpus_name)
        if corpus_dir is None or not corpus_dir.is_dir():
            raise RuntimeSafetyError(f"Decoder {decoder} has no registered corpus directory")
        seed = registration["valid_seed"]
        seed_record = None
        if seed is not None:
            seed_path = corpus_dir / seed["name"]
            if not seed_path.is_file():
                raise RuntimeSafetyError(f"Decoder {decoder} is missing golden seed {seed_path}")
            actual_hash = hashlib.sha256(seed_path.read_bytes()).hexdigest()
            if actual_hash != seed["sha256"]:
                raise RuntimeSafetyError(
                    f"Decoder {decoder} golden seed differs from the reviewed SHA-256: {seed_path}"
                )
            seed_record = {
                "path": str(seed_path.relative_to(ROOT)).replace(os.sep, "/"),
                "sha256": actual_hash,
            }
        targets.add(registration["target"])
        records.append(
            {
                "decoder": decoder,
                "target": registration["target"],
                "source": registration["source"],
                "corpus": corpus_name,
                "valid_seed": seed_record,
            }
        )
    expected_targets = {
        "tes3mp_spatial_round_trip_fuzz",
        "tes3mp_protocol_frame_fuzz",
        "tes3mp_protocol_handshake_fuzz",
        "tes3mp_protocol_authentication_fuzz",
        "tes3mp_protocol_exchange_fuzz",
        "tes3mp_protocol_pose_fuzz",
        "tes3mp_character_creation_protocol_fuzz",
    }
    if targets != expected_targets:
        raise RuntimeSafetyError(f"Decoder registry target mismatch: {sorted(targets)}")
    return records


def fuzz_command(
    profile: str,
    fuzz_seconds: int,
    artifact_dir: pathlib.Path,
    *,
    target: str = "tes3mp_spatial_round_trip_fuzz",
    corpus_dir: pathlib.Path = CORPUS_DIR,
    maximum_input_bytes: int = MAX_CORPUS_FILE_BYTES,
) -> list[str]:
    executable = executable_path(profile, target)
    return [
        str(executable),
        f"-max_total_time={fuzz_seconds}",
        "-timeout=5",
        "-rss_limit_mb=512",
        f"-max_len={maximum_input_bytes}",
        "-print_final_stats=1",
        f"-artifact_prefix={artifact_dir}{os.sep}",
        str(corpus_dir),
    ]


def run_command(
    command: list[str], *, environment: dict[str, str], cwd: pathlib.Path, log_path: pathlib.Path
) -> str:
    rendered = subprocess.list2cmdline(command)
    print(f"+ {rendered}", flush=True)
    result = subprocess.run(
        command,
        cwd=cwd,
        env=environment,
        check=False,
        text=True,
        encoding="utf-8",
        errors="replace",
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    output = result.stdout or ""
    print(output, end="", flush=True)
    with log_path.open("a", encoding="utf-8") as stream:
        stream.write(f"+ {rendered}\n")
        stream.write(output)
        if output and not output.endswith("\n"):
            stream.write("\n")
    if result.returncode != 0:
        raise RuntimeSafetyError(f"Command failed with exit code {result.returncode}: {rendered}")
    return output


def read_compiler(build_dir: pathlib.Path) -> dict[str, str]:
    candidates = sorted((build_dir / "CMakeFiles").glob("*/CMakeCXXCompiler.cmake"))
    for path in candidates:
        text = path.read_text(encoding="utf-8", errors="replace")
        compiler_id = re.search(r'set\(CMAKE_CXX_COMPILER_ID "([^"]+)"\)', text)
        compiler_version = re.search(r'set\(CMAKE_CXX_COMPILER_VERSION "([^"]+)"\)', text)
        compiler_path = re.search(r'set\(CMAKE_CXX_COMPILER "([^"]+)"\)', text)
        if compiler_id and compiler_version and compiler_path:
            if compiler_id.group(1) != "Clang" or not compiler_version.group(1).startswith("18."):
                raise RuntimeSafetyError("Configured safety build did not resolve Clang 18")
            return {
                "path": compiler_path.group(1),
                "id": compiler_id.group(1),
                "version": compiler_version.group(1),
            }
    raise RuntimeSafetyError("CMake did not record a C++ compiler identity")


def verify_instrumented_compile_commands(profile: str, build_dir: pathlib.Path) -> list[str]:
    path = build_dir / "compile_commands.json"
    if not path.is_file():
        raise RuntimeSafetyError("Safety build did not export compile_commands.json")
    entries = json.loads(path.read_text(encoding="utf-8"))
    expected = set(EXPECTED_COMPILED_SOURCES)
    if profile == "asan-ubsan":
        expected.add("tests/fuzz/spatial_round_trip_fuzz.cpp")
        expected.add("tests/fuzz/protocol_frame_fuzz.cpp")
        expected.add("tests/fuzz/protocol_handshake_fuzz.cpp")
        expected.add("tests/fuzz/protocol_authentication_fuzz.cpp")
        expected.add("tests/fuzz/protocol_exchange_fuzz.cpp")
        expected.add("tests/fuzz/protocol_pose_fuzz.cpp")
        expected.add("tests/fuzz/character_creation_protocol_fuzz.cpp")
        required_flag = "-fsanitize=address,undefined"
    else:
        required_flag = "-fsanitize=thread"

    observed: dict[str, str] = {}
    source_root = SOURCE_DIR.resolve()
    for entry in entries:
        source = pathlib.Path(entry["file"])
        if not source.is_absolute():
            source = pathlib.Path(entry["directory"]) / source
        try:
            relative = source.resolve().relative_to(source_root).as_posix()
        except ValueError:
            continue
        command = entry.get("command") or " ".join(entry.get("arguments", []))
        observed[relative] = command

    missing = sorted(expected - observed.keys())
    if missing:
        raise RuntimeSafetyError(f"Safety build omitted expected owned sources: {missing}")
    uninstrumented = sorted(source for source in expected if required_flag not in observed[source])
    if uninstrumented:
        raise RuntimeSafetyError(f"Safety profile omitted instrumentation for owned sources: {uninstrumented}")
    return sorted(expected)


def write_json(path: pathlib.Path, value: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def execute(profile: str, fuzz_seconds: int) -> pathlib.Path:
    validate_request(profile, fuzz_seconds)
    cmake = find_tool("cmake", "TES3MP_CMAKE")
    ctest = find_tool("ctest", "TES3MP_CTEST")
    ninja = find_tool("ninja", "TES3MP_NINJA")
    environment = profile_environment(profile)
    build_dir = pathlib.Path(PROFILES[profile]["build_dir"])
    evidence_dir = build_dir / "evidence"
    artifact_dir = build_dir / "fuzzer-artifacts"
    if evidence_dir.exists():
        shutil.rmtree(evidence_dir)
    if artifact_dir.exists():
        shutil.rmtree(artifact_dir)
    evidence_dir.mkdir(parents=True, exist_ok=True)
    artifact_dir.mkdir(parents=True, exist_ok=True)
    log_path = evidence_dir / "runtime-safety.log"
    log_path.write_text("", encoding="utf-8")

    corpus = verify_corpus()
    protocol_frame_corpus = verify_protocol_frame_corpus()
    protocol_handshake_corpus = verify_protocol_handshake_corpus()
    protocol_authentication_corpus = verify_protocol_authentication_corpus()
    protocol_exchange_corpus = verify_protocol_exchange_corpus()
    protocol_pose_corpus = verify_protocol_pose_corpus()
    character_creation_corpus = verify_character_creation_corpus()
    decoder_registry = verify_decoder_registry()
    try:
        run_command(configure_command(cmake, profile), environment=environment, cwd=SOURCE_DIR, log_path=log_path)
        run_command(build_command(cmake, profile), environment=environment, cwd=SOURCE_DIR, log_path=log_path)
        instrumented_sources = verify_instrumented_compile_commands(profile, build_dir)
        for name in CONTRACT_EXECUTABLES:
            if not executable_path(profile, name).is_file():
                raise RuntimeSafetyError(f"Expected contract executable is missing: {name}")
        run_command(test_command(ctest, profile), environment=environment, cwd=SOURCE_DIR, log_path=log_path)
        if fuzz_seconds:
            run_command(
                fuzz_command(profile, fuzz_seconds, artifact_dir),
                environment=environment,
                cwd=SOURCE_DIR,
                log_path=log_path,
            )
            run_command(
                fuzz_command(
                    profile,
                    fuzz_seconds,
                    artifact_dir,
                    target="tes3mp_protocol_frame_fuzz",
                    corpus_dir=PROTOCOL_FRAME_CORPUS_DIR,
                    maximum_input_bytes=MAX_PROTOCOL_FRAME_BYTES + 1,
                ),
                environment=environment,
                cwd=SOURCE_DIR,
                log_path=log_path,
            )
            run_command(
                fuzz_command(
                    profile,
                    fuzz_seconds,
                    artifact_dir,
                    target="tes3mp_protocol_pose_fuzz",
                    corpus_dir=PROTOCOL_POSE_CORPUS_DIR,
                    maximum_input_bytes=TES3MP_PRESENTATION_SAMPLE_MAX_BYTES + 1,
                ),
                environment=environment,
                cwd=SOURCE_DIR,
                log_path=log_path,
            )
            run_command(
                fuzz_command(
                    profile,
                    fuzz_seconds,
                    artifact_dir,
                    target="tes3mp_protocol_exchange_fuzz",
                    corpus_dir=PROTOCOL_EXCHANGE_CORPUS_DIR,
                    maximum_input_bytes=TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES + 1,
                ),
                environment=environment,
                cwd=SOURCE_DIR,
                log_path=log_path,
            )
            run_command(
                fuzz_command(
                    profile,
                    fuzz_seconds,
                    artifact_dir,
                    target="tes3mp_protocol_handshake_fuzz",
                    corpus_dir=PROTOCOL_HANDSHAKE_CORPUS_DIR,
                    maximum_input_bytes=TES3MP_SESSION_CONTROL_MAX_BYTES + 1,
                ),
                environment=environment,
                cwd=SOURCE_DIR,
                log_path=log_path,
            )
            run_command(
                fuzz_command(
                    profile,
                    fuzz_seconds,
                    artifact_dir,
                    target="tes3mp_protocol_authentication_fuzz",
                    corpus_dir=PROTOCOL_AUTHENTICATION_CORPUS_DIR,
                    maximum_input_bytes=TES3MP_SESSION_CONTROL_MAX_BYTES + 1,
                ),
                environment=environment,
                cwd=SOURCE_DIR,
                log_path=log_path,
            )
            run_command(
                fuzz_command(
                    profile,
                    fuzz_seconds,
                    artifact_dir,
                    target="tes3mp_character_creation_protocol_fuzz",
                    corpus_dir=CHARACTER_CREATION_CORPUS_DIR,
                    maximum_input_bytes=TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES + 1,
                ),
                environment=environment,
                cwd=SOURCE_DIR,
                log_path=log_path,
            )
    except RuntimeSafetyError as error:
        write_json(
            evidence_dir / "runtime-safety-failure.json",
            {
                "schema_version": 1,
                "source_commit": subprocess.check_output(
                    ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True, encoding="utf-8"
                ).strip(),
                "host": {
                    "system": platform.system(),
                    "release": platform.release(),
                    "architecture": platform.machine(),
                },
                "profile": profile,
                "error": str(error),
                "log": str(log_path.relative_to(ROOT)).replace(os.sep, "/"),
            },
        )
        raise

    evidence_path = evidence_dir / "runtime-safety.json"
    write_json(
        evidence_path,
        {
            "schema_version": 1,
            "recorded_at_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
            "source_commit": subprocess.check_output(
                ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True, encoding="utf-8"
            ).strip(),
            "host": {
                "system": platform.system(),
                "release": platform.release(),
                "architecture": platform.machine(),
            },
            "profile": profile,
            "sanitizers": PROFILES[profile]["sanitizers"],
            "toolchain": {
                "cmake": run_command(
                    [cmake, "--version"], environment=environment, cwd=SOURCE_DIR, log_path=log_path
                ).splitlines()[0],
                "ninja": run_command(
                    [ninja, "--version"], environment=environment, cwd=SOURCE_DIR, log_path=log_path
                ).strip(),
                "cxx": read_compiler(build_dir),
            },
            "contracts": list(CONTRACT_EXECUTABLES),
            "instrumented_sources": instrumented_sources,
            "fuzz": {
                "targets": (
                    [
                        "tes3mp_spatial_round_trip_fuzz",
                        "tes3mp_protocol_frame_fuzz",
                        "tes3mp_protocol_handshake_fuzz",
                        "tes3mp_protocol_authentication_fuzz",
                        "tes3mp_protocol_exchange_fuzz",
                        "tes3mp_protocol_pose_fuzz",
                        "tes3mp_character_creation_protocol_fuzz",
                    ]
                    if profile == "asan-ubsan"
                    else []
                ),
                "seconds": fuzz_seconds,
                "corpora": {
                    "spatial_round_trip": corpus,
                    "protocol_frame": protocol_frame_corpus,
                    "protocol_handshake": protocol_handshake_corpus,
                    "protocol_authentication": protocol_authentication_corpus,
                    "protocol_exchange": protocol_exchange_corpus,
                    "protocol_pose": protocol_pose_corpus,
                    "character_creation_protocol": character_creation_corpus,
                },
                "maximum_input_bytes": {
                    "spatial_round_trip": MAX_CORPUS_FILE_BYTES,
                    "protocol_frame": MAX_PROTOCOL_FRAME_BYTES + 1,
                    "protocol_handshake": TES3MP_SESSION_CONTROL_MAX_BYTES + 1,
                    "protocol_authentication": TES3MP_SESSION_CONTROL_MAX_BYTES + 1,
                    "protocol_exchange": TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES + 1,
                    "protocol_pose": TES3MP_PRESENTATION_SAMPLE_MAX_BYTES + 1,
                    "character_creation_protocol": TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES + 1,
                },
                "parser_max_bytes": {
                    "spatial_round_trip": MAX_SPATIAL_SNAPSHOT_BYTES,
                    "protocol_frame": MAX_PROTOCOL_FRAME_BYTES,
                    "protocol_handshake": TES3MP_SESSION_CONTROL_MAX_BYTES,
                    "protocol_authentication": TES3MP_SESSION_CONTROL_MAX_BYTES,
                    "protocol_exchange": TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES,
                    "protocol_pose": TES3MP_PRESENTATION_SAMPLE_MAX_BYTES,
                    "character_creation_protocol": TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES,
                },
                "decoder_registry": decoder_registry,
            },
            "artifacts": {
                "log": str(log_path.relative_to(ROOT)).replace(os.sep, "/"),
                "fuzzer_reproducers": str(artifact_dir.relative_to(ROOT)).replace(os.sep, "/"),
            },
        },
    )
    print(f"TES3MP runtime-safety profile passed; evidence: {evidence_path}")
    return evidence_path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", required=True, choices=sorted(PROFILES))
    parser.add_argument("--fuzz-seconds", type=int, default=0)
    arguments = parser.parse_args()
    try:
        execute(arguments.profile, arguments.fuzz_seconds)
    except RuntimeSafetyError as error:
        print(f"TES3MP runtime-safety profile failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
