"""Exercise authoritative town greetings/topics through two stock dialogue windows."""
import argparse
import json
import math
from pathlib import Path
import time

from capture_native_character_desktop import capture


def verify(args):
    checks = []

    def exercise(command, wait, rows):
        def target(role):
            # Record identity comes from the rendered actor's ordinary delegate;
            # no player/NPC pose or canonical state is injected.
            poses = rows(role, "native_actor_pose")
            return next((v for v in reversed(poses) if v["placement"] == args.placement), None)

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
            command(role, f"facenpc {json.dumps(args.npc)}")
            command(role, "autowalk")
            try:
                deadline = time.monotonic() + 30
                while time.monotonic() < deadline:
                    sample = command(role, f"facenpc {json.dumps(args.npc)}")
                    npc = target(role)
                    if npc and math.dist(sample["position"][:2], [npc["x"], npc["y"]]) < 100 \
                            and sample["focus"].lower() == args.npc.lower():
                        break
                    time.sleep(.1)
                else:
                    command(role, "screenshot")
                    raise RuntimeError(role + ": could not approach the town NPC through ordinary movement")
            finally:
                command(role, "autowalk")
            command(role, f"facenpc {json.dumps(args.npc)}")
            count = len(rows(role, "personal_dialogue_presented"))
            command(role, f"activatenpc {json.dumps(args.npc)}")
            greeting = wait(lambda: next((v for v in rows(role, "personal_dialogue_presented")[count:]
                if v["speaker"] == args.placement and v["response"] and v["topic"] == "@greeting"), None),
                role + ": committed stock greeting", 10)
            if not greeting.get("topics"):
                raise RuntimeError(role + ": greeting discovered no stock topics")
            topic = greeting["topics"][0]
            count = len(rows(role, "personal_dialogue_presented"))
            command(role, f"dialoguetopic {json.dumps(topic)}")
            response = wait(lambda: next((v for v in rows(role, "personal_dialogue_presented")[count:]
                if v["speaker"] == args.placement and v["response"] and v["topic"] == topic), None),
                role + ": committed stock topic", 10)
            command(role, "screenshot")
            checks.append(dict(role=role, npc=args.npc, greeting=greeting["response"], topic=topic,
                response=response["response"], revision=response["revision"]))
            command(role, "dialogueclose")
            # Leave room for the other real player to approach the shared hull.
            command(role, "faceaway")
            command(role, "autowalk")
            time.sleep(.7)
            command(role, "autowalk")
        (args.output / "town-dialogue.json").write_text(json.dumps(dict(success=True, checks=checks), indent=2) + "\n")

    capture(args, exercise)
    print("PASS stock town dialogue for both rendered characters", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("phase", choices=("complete", "restart"))
    for name in ("runtime", "output", "binary", "profiles", "server-binary"):
        parser.add_argument("--" + name, type=lambda p: Path(p).resolve(), required=True)
    parser.add_argument("--npc", default="indrele rathryon")
    parser.add_argument("--placement", type=int, default=9223372036854904769)
    parser.add_argument("--cell", default="Seyda Neen")
    parser.add_argument("--connection-timeout-ms", type=int, default=60000)
    parser.add_argument("--starting-clothes", action="store_true", help="Allow the campaign's canonical starter inventory")
    args = parser.parse_args()
    args.steps = None
    args.interactive_seconds = 0
    args.allow_starting_inventory = args.starting_clothes
    verify(args)
