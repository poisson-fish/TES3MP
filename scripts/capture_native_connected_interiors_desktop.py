"""Verify a stock teleport door with two rendered authoritative clients.

Start both characters within reach of the supplied exterior entrance. Activation
uses normal focus/delegates; the driver never submits a teleport or edits a save.
"""
import argparse
import json
import math
from pathlib import Path
import time

from capture_native_character_desktop import capture


def position(value):
    try:
        xyz = tuple(float(v) for v in value.split(":"))
        if len(xyz) != 3 or any(not math.isfinite(v) or abs(v) > 1e6 for v in xyz):
            raise ValueError()
        return xyz
    except ValueError as error:
        raise argparse.ArgumentTypeError("Expected bounded X:Y:Z coordinates") from error


def verify(args):
    checks = []

    def exercise(command, wait, rows):
        for role in ("Alice", "Bob"):
            for _ in range(16):
                ui = command(role, "uistate", "traversal_ui")
                buttons = [b for b in ui["buttons"] if b["caption"].strip().lower() == "ok"]
                if not buttons:
                    break
                button = buttons[0]
                command(role, f'uiclick {button["x"]} {button["y"]}', "traversal_ui")
            command(role, "close")

        for role in ("Alice", "Bob"):
            if args.phase == "complete":
                def aim():
                    observed = command(role, "observe")
                    x, y, z = observed["position"]
                    yaw = math.atan2(args.entrance_position[0] - x, args.entrance_position[1] - y)
                    command(role, f"pose {x} {y} {z} 0 {yaw}")
                    time.sleep(.3)
                    observed = command(role, "observe")
                    return observed if observed["focus"].casefold() == args.entrance_record.casefold() else None

                before = wait(aim, role + " exterior door focus", timeout=12)
                if before["authority_cell"] != args.outside_space or before["baseline_cell"] != args.outside_space:
                    raise RuntimeError(role + ": entrance is not in the expected exterior")
                command(role, "activate " + json.dumps(args.entrance_record))
                inside = wait(lambda: (v if (v := command(role, "observe"))["authority_cell"] == args.destination_space
                    and v["baseline_cell"] == args.destination_space else None), role + " authoritative interior transition")
                if role == "Alice":
                    bob = command("Bob", "observe")
                    if bob["authority_cell"] != args.outside_space or bob["baseline_cell"] != args.outside_space:
                        raise RuntimeError("A's entry moved B from the exterior")
                    checks.append(dict(split=True, Bob_remained_exterior=True))
            else:
                inside = command(role, "observe")
            if (inside["authority_cell"] != args.destination_space or inside["baseline_cell"] != args.destination_space
                    or inside["cell"].casefold() != args.destination.casefold() or not inside["inventory_matches"]):
                raise RuntimeError(role + ": committed interior/profile recovery differs")
            checks.append(dict(role=role, cell=inside["cell"], authority_cell=inside["authority_cell"],
                baseline_cell=inside["baseline_cell"], inventory_matches=True))
            command(role, "screenshot")

    args.steps = None
    args.interactive_seconds = 0
    capture(args, exercise)
    (args.output / "connected-interiors.json").write_text(json.dumps(
        dict(success=True, phase=args.phase, checks=checks), indent=2) + "\n")
    print("PASS connected interiors " + args.phase + ": baselines, split/regroup, profiles and reconnect")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("phase", choices=("complete", "restart"))
    for name in ("runtime", "output", "binary", "profiles", "server-binary"):
        parser.add_argument("--" + name, type=lambda p: Path(p).resolve(), required=True)
    parser.add_argument("--cell", default="Seyda Neen")
    parser.add_argument("--entrance-record", default="ex_common_door_01")
    parser.add_argument("--entrance-position", type=position, default=position("-12295.5:-70033.1:444.112"))
    parser.add_argument("--outside-space", type=int, default=1)
    parser.add_argument("--destination-space", type=int, default=3)
    parser.add_argument("--destination", default="Seyda Neen, Arrille's Tradehouse")
    parser.add_argument("--connection-timeout-ms", type=int, default=60000)
    args = parser.parse_args()
    if not 1000 <= args.connection_timeout_ms <= 120000:
        parser.error("Connection timeout outside 1,000..120,000 ms")
    if not 1 <= args.outside_space <= 256 or not 1 <= args.destination_space <= 256:
        parser.error("Cell spaces outside 1..256")
    verify(args)
