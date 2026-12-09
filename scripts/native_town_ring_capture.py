"""Town navigation/replica observations around the stock acquisition proof.

Only camera direction, normal movement and semantic stock UI input are driven.
No canonical poses, items, scripts or saves are written by this driver.
"""
import math
import re
import time


class TownNavigation:
    def __init__(self, result, command, wait, screenshot):
        self.result = result
        self.command, self.wait, self.screenshot = command, wait, screenshot

    def dismiss_notices(self, role):
        for _ in range(16):
            ui = self.command(role, "uistate", "traversal_ui")
            buttons = [b for b in ui["buttons"] if b["caption"].strip().lower() == "ok"]
            if not buttons:
                return
            b = buttons[0]
            self.command(role, f'uiclick {b["x"]} {b["y"]}', "traversal_ui")

    def move(self, role, target, label, distance=150):
        self.dismiss_notices(role)
        start = self.command(role, "observe")["position"]
        walking = False
        try:
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                point = target()
                observed = self.command(role, "observe")
                x, y, z = observed["position"]
                if math.dist((x, y), point[:2]) < distance:
                    break
                self.command(role, f"facepoint {point[0]} {point[1]} {point[2] + 128}")
                if not walking:
                    self.command(role, "autowalk")
                    walking = True
                time.sleep(.1)
            else:
                self.screenshot(role, label + "-blocked")
                raise RuntimeError(role + ": ordinary town movement blocked approaching " + label)
        finally:
            if walking:
                self.command(role, "autowalk")
        end = self.command(role, "observe")["position"]
        self.result["checks"].append(dict(role=role, town_movement=label, start=start, end=end,
            travelled=math.dist(start, end)))

    def door(self, role, record, point, destination):
        self.move(role, lambda: point, record, 95)
        focused = False
        for height in (64, 96, 0, 128):
            self.command(role, f"facepoint {point[0]} {point[1]} {point[2] + height}")
            time.sleep(.2)
            if self.command(role, "observe")["focus"].casefold() == record.casefold():
                focused = True
                break
        if not focused:
            self.screenshot(role, "door-focus-blocked")
            raise RuntimeError(role + ": stock door focus missing: " + record)
        self.command(role, 'activate "' + record + '"')
        arrived = self.wait(lambda: (v if (v := self.command(role, "observe"))["authority_cell"] == destination
            and v["baseline_cell"] == destination else None), role + " connected cell transition")
        if not arrived["inventory_matches"]:
            raise RuntimeError("Connected interior changed rendered inventory")
        self.dismiss_notices(role)
        self.screenshot(role, "door-" + str(len(self.result["checks"])))
        peer = "Bob" if role == "Alice" else "Alice"
        other = self.command(peer, "observe")
        if other["authority_cell"] != 1 or other["baseline_cell"] != 1:
            raise RuntimeError("Door transition moved the other character")
        self.result["checks"].append(dict(role=role, connected_interior=True, door=record,
            destination=arrived["cell"], authority_cell=destination, baseline_cell=destination,
            inventory_matches=True, peer_retained_exterior=True))


class TownRing(TownNavigation):
    def __init__(self, runtime, result, evidence, command, wait, screenshot, latest):
        super().__init__(result, command, wait, screenshot)
        self.evidence, self.latest = evidence, latest
        descriptor = (runtime / "native.txt").read_text()
        match = re.search(r'acquisitions 1 story \d+ container (\d+) item "ring_keley" count 1', descriptor)
        self.source = int(match[1]) if match else 9223372036854948659
        self.result["town_acquisition"] = True
        self.courtyard = dict.fromkeys(("Alice", "Bob"), True)

    def prepare(self):
        for role in ("Alice", "Bob"):
            self.dismiss_notices(role)
            self.command(role, "close")
            self.command(role, f"selectcontainer {self.source}")
        self.wait(lambda: all(self.latest(r, "traversal_inventory")["container_id"] == self.source
            for r in ("Alice", "Bob")), "authored town container baselines")

    def approach_source(self, role):
        if not self.courtyard[role]:
            self.door(role, "chargendoorjournal", (-10275.1, -71635.6, 260.52), 4)
            self.door(role, "ex_nord_door_01", (1151.44, -260.269, 302.774), 1)
            self.courtyard[role] = True
        self.move(role, lambda: (-10781.1, -71863.1, 185.371), "ring-barrel", 170)
        self.command(role, f"selectcontainer {self.source}")

    def approach_fargoth(self, role):
        if self.courtyard[role]:
            self.door(role, "chargen door captain", (-10659.2, -71944.8, 272.577), 4)
            self.door(role, "CharGen Exit Door", (1184.6, -732.531, 304.002), 1)
            self.courtyard[role] = False
        def point():
            poses = self.evidence.rows(role, "native_actor_pose")
            npc = next((p for p in reversed(poses) if p["placement"] == 9223372036854904772), None)
            if not npc:
                raise RuntimeError("Rendered authored Fargoth replica missing")
            return npc["x"], npc["y"], npc["z"]
        self.move(role, point, "Fargoth", 170)
        self.command(role, 'facenpc "fargoth"')

    def clear_source(self, role):
        # Leave the shared door arrival and the other player's approach clear.
        self.door(role, "chargen door captain", (-10659.2, -71944.8, 272.577), 4)
        self.door(role, "CharGen Exit Door", (1184.6, -732.531, 304.002), 1)
        self.courtyard[role] = False
        self.move(role, lambda: (-10100, -71400, 200), "clear-courtyard-route", 50)

    def verify_routines(self):
        canonical = {}
        for role in ("Alice", "Bob"):
            movers = []
            samples = {}
            for row in self.evidence.rows(role, "native_actor_sample"):
                samples.setdefault(row["placement"], []).append(row)
            for identity, values in samples.items():
                first = (values[0]["x"], values[0]["y"], values[0]["z"])
                excursion = max(math.dist(first, (v["x"], v["y"], v["z"])) for v in values)
                if excursion > 16:
                    movers.append(dict(placement=identity, excursion=excursion))
            canonical[role] = {identity: {v["tick"]: (v["x"], v["y"], v["z"]) for v in samples[identity]}
                for identity in (v["placement"] for v in movers)}
            if len(movers) < 2:
                raise RuntimeError(role + ": town authored routines did not continue during ring flow")
            self.result["checks"].append(dict(role=role, town_routines=True, movers=movers))
        shared = canonical["Alice"].keys() & canonical["Bob"].keys()
        matched = []
        for identity in shared:
            a, b = canonical["Alice"][identity], canonical["Bob"][identity]
            common = a.keys() & b.keys()
            if len(common) >= 8:
                if any(a[t] != b[t] for t in common):
                    raise RuntimeError("Town clients disagree on a committed authored routine")
                matched.append(dict(placement=identity, matching_ticks=len(common)))
        if len(matched) < 2:
            raise RuntimeError("Insufficient shared town routine samples")
        self.result["checks"].append(dict(town_routine_coherence=True, actors=matched))
