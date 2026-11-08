"""Verify the stock town roster and authored movement on two rendered clients.

Uses the normal character/reconnect capture and its authenticated delegates.
Runtime/content inputs stay in build/; this driver never changes a campaign.
"""
import argparse
import json
import math
import os
from pathlib import Path
import re
import subprocess
import time

from capture_native_character_desktop import capture


def verify(args):
    descriptor = (args.runtime / "native.txt").read_text()
    config = json.loads(re.search(r'^config (".*")$', descriptor, re.M)[1])
    environment = os.environ.copy()
    deps = Path(__file__).resolve().parents[1] / "deps/installed/x64-windows/bin"
    environment["PATH"] = os.pathsep.join((str(args.server_binary.parent), str(deps), environment.get("PATH", "")))
    inspection = subprocess.run([str(args.server_binary.parent / "tes3mp_native_bootstrap.exe"),
        "--inspect-actors", config, args.selector], env=environment, check=True, capture_output=True, text=True)
    roster = {}
    for line in inspection.stdout.splitlines():
        match = re.match(r'^actor=(\d+) record=("(?:\\.|[^"\\])*").*? position=([^ ]+)(.*)$', line)
        if not match:
            continue
        identity, record, position, policy = match.groups()
        distances = [int(v) for v in re.findall(r'wander_distance=(-?\d+)', policy)]
        roster[int(identity)] = dict(record=json.loads(record), origin=[float(v) for v in position.split(":")],
            moving=any(v > 0 for v in distances) or "travel=1" in policy)
    if not 2 <= len(roster) <= 37 or sum(v["moving"] for v in roster.values()) < 2:
        raise RuntimeError("Town input must exercise multiple authored moving actors")

    def exercise(command, wait, rows):
        for role in ("Alice", "Bob"):
            # Dismiss the stock first-use menu notices through their real GUI
            # buttons. They otherwise obscure the screenshots while AI runs.
            for _ in range(16):
                state = command(role, "uistate", "traversal_ui")
                buttons = [b for b in state["buttons"] if b["caption"].strip().lower() == "ok"]
                if not buttons: break
                button = buttons[0]
                command(role, f'uiclick {button["x"]} {button["y"]}', "traversal_ui")
                time.sleep(.1)
            command(role, "close")
            command(role, "thirdperson")
            for _ in range(4):
                command(role, "turnright")
                time.sleep(.25)
                command(role, "screenshot")
    capture(args, exercise)
    prior = json.loads((args.output / "result.json").read_text())
    report = dict(success=False, phase=args.phase, character=prior, actors={}, clients={})
    try:
        data = {role: [json.loads(line) for line in (args.output / (role + ".ndjson")).read_text().splitlines()]
            for role in ("Alice", "Bob")}
        canonical = {role: {} for role in data}
        for identity, policy in roster.items():
            details = dict(**policy, clients={})
            for role, rows in data.items():
                samples = [r for r in rows if r.get("event") == "native_actor_sample" and r["placement"] == identity]
                frames = [r for r in rows if r.get("event") == "native_actor_pose" and r["placement"] == identity]
                if len(samples) < 8 or len(frames) < 30:
                    raise RuntimeError(f"{role}: missing town replica {policy['record']}")
                canonical[role][identity] = {r["tick"]: r for r in samples}
                point = lambda r: (r["x"], r["y"], r["z"])
                excursion = max(math.dist(point(samples[0]), point(r)) for r in samples)
                rendered = max(math.dist(point(frames[0]), point(r)) for r in frames)
                clips = [r for r in rows if r.get("event") == "locomotion_frame" and r.get("kind") == 2
                    and r.get("id") == identity and r.get("group") in ("walkforward", "runforward")]
                if policy["moving"] and (excursion <= 16 or rendered <= 16 or len({r["clip_time"] for r in clips}) < 3):
                    raise RuntimeError(f"{role}: authored NPC remained stationary: {policy['record']} ({excursion:.1f} units)")
                details["clients"][role] = dict(samples=len(samples), rendered_frames=len(frames),
                    excursion_units=excursion, rendered_excursion_units=rendered, walking_frames=len(clips),
                    first=point(samples[0]), last=point(samples[-1]))
            a, b = canonical["Alice"][identity], canonical["Bob"][identity]
            common = a.keys() & b.keys()
            if len(common) < 8 or any(any(a[t][axis] != b[t][axis] for axis in ("x", "y", "z")) for t in common):
                raise RuntimeError(f"Town clients disagree on authoritative actor {policy['record']}")
            details["matching_ticks"] = len(common)
            report["actors"][str(identity)] = details
        report.update(success=True, roster_size=len(roster), authored_movers=sum(v["moving"] for v in roster.values()),
            screenshots=[p.name for p in args.output.glob("*.png")])
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (args.output / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"PASS stock town: {report['roster_size']} replicas, {report['authored_movers']} authored movers, peers agree")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("phase", choices=("complete", "restart"))
    for name in ("runtime", "output", "binary", "profiles", "server-binary"):
        parser.add_argument("--" + name, type=lambda p: Path(p).resolve(), required=True)
    parser.add_argument("--cell", default="Seyda Neen")
    parser.add_argument("--selector", default="exterior:-2:-9")
    parser.add_argument("--interactive-seconds", type=int, choices=range(30, 121), default=45)
    args = parser.parse_args()
    args.steps = None
    verify(args)
