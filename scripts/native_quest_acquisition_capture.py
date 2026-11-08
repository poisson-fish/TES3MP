"""Rendered stock container take and unchanged Fargoth surrender, with spent-right recovery.

Semantic GUI input, not physical mouse acceptance. No grants, script invocations,
inventory commands or save edits are injected by this driver.
"""
from native_combat_families_capture import record_id


def verify_acquisition(result, previous, evidence, command, wait, view, screenshot, latest, town=None):
    roles = ("Alice", "Bob")
    ring = record_id("ring_keley")
    wait(lambda: all(view(r, 91) and latest(r, "traversal_inventory") for r in roles),
         "both acquisition story/inventory baselines")
    for role in roles:
        command(role, "close")

    def inventory(role):
        return latest(role, "traversal_inventory")

    def held(role):
        return sum(s["count"] for s in inventory(role)["player"] if s["item"] == ring)

    def stage(role):
        return next((q["index"] for q in view(role, 91)["quests"]
                     if q["topic"].lower() == "ms_fargothring"), 0)

    source = previous["source"] if previous else inventory("Alice")["container"]
    rings = [s for s in source if s["item"] == ring]
    if len(rings) != 1 or rings[0]["count"] != 1:
        raise RuntimeError("Acquisition proof requires one authored stock ring")
    source_ring = rings[0]
    result["source"] = source
    result["content"] = ["Morrowind.esm: fargoth, LocalState, ring_keley, ring, MS_FargothRing"]

    def assert_source():
        if any(inventory(r)["container"] != source for r in roles):
            raise RuntimeError("Quest take depleted or changed the public source identity/state")

    def observe(role, label):
        row = command(role, "observe")
        if not row["inventory_matches"]:
            raise RuntimeError("Rendered inventory differs from the committed baseline")
        assert_source()
        screenshot(role, label)

    def take(role, allowed, label):
        if town:
            town.approach_source(role)
        command(role, "open")
        observe(role, label + "-before")
        start = len(evidence.rows(role, "native_take_intent_captured"))
        old = inventory(role)
        tick = latest(role, "native_player_sample")["tick"]
        command(role, 'take "ring_keley"')
        captured = wait(lambda: (rows[-1] if len(rows := evidence.rows(role, "native_take_intent_captured")) > start else None),
                        role + " stock single-stack take captured")
        # Inventory revisions advance on mutation, not on every player tick.
        # Direct transport: settle across a second of authoritative physics.
        wait(lambda: latest(role, "native_player_sample")["tick"] >= tick + 30
             and held(role) == int(allowed), role + " settled acquisition balance")
        if allowed:
            acquired = [s for s in inventory(role)["player"] if s["item"] == ring]
            if len(acquired) != 1 or acquired[0]["stack"] == source_ring["stack"] or any(
                    acquired[0][k] != source_ring[k] for k in ("item", "count", "condition", "charge", "soul")):
                raise RuntimeError("Acquisition did not copy stock item state into an independent identity")
        elif inventory(role)["player"] != old["player"]:
            raise RuntimeError("Spent-right retry changed inventory")
        observe(role, label + "-after")
        command(role, "close")
        result["checks"].append(dict(role=role, phase=label, stock_take_captured=True,
            granted=allowed, held=held(role), retained_source=True,
            captured_revision=captured["inventory_revision"], settled_revision=inventory(role)["inventory_revision"],
            settled_tick=latest(role, "native_player_sample")["tick"]))

    def surrender(role):
        if town:
            town.approach_fargoth(role)
        command(role, 'dialoguestart "fargoth"')
        command(role, 'dialoguetopic "ring (story 91)"' if town else 'dialoguetopic "ring"')
        wait(lambda: len(view(role, 91)["choices"]) == 2, role + " stock Fargoth yes/no choice")
        screenshot(role, "stock-ring-choice")
        command(role, "dialoguechoice 2")
        wait(lambda: stage(role) == 100 and held(role) == 0 and not view(role, 91)["choices"],
             role + " stock surrender spent ring and completed journal")
        screenshot(role, "stock-ring-surrender")
        command(role, "dialogueclose")
        command(role, "journal")
        screenshot(role, "stock-ring-journal")
        command(role, "close")
        assert_source()
        result["checks"].append(dict(role=role, stock_surrender=True, journal=stage(role), held=held(role)))

    def silent(rows, old):
        return all(not row["response"] and not row["messages"] and all(row[k] == old[k]
                   for k in ("revision", "quests", "choices", "command", "topic"))
                   for row in rows if row["story"] == 91)

    def reconnect(role):
        old = view(role, 91)
        old_items = inventory(role)["player"]
        start = len(evidence.rows(role, "personal_dialogue_presented"))
        count = len(evidence.rows(role, "phase8_desktop_status"))
        command(role, "disconnectbrief")
        wait(lambda: any(row.get("status") == "resumed"
             for row in evidence.rows(role, "phase8_desktop_status")[count:]), role + " resumed", 60)
        wait(lambda: view(role, 91)["generation"] > old["generation"], role + " recovered story")
        if (not silent(evidence.rows(role, "personal_dialogue_presented")[start:], old)
                or inventory(role)["player"] != old_items):
            raise RuntimeError("Reconnect replayed quest output or changed progression/items")
        assert_source()
        result["checks"].append(dict(role=role, reconnect=True, silent=True, journal=stage(role), held=held(role)))

    if previous:
        if not previous.get("quest_acquisition"):
            raise RuntimeError("Recovery input is not acquisition evidence")
        for role in roles:
            if (not silent(evidence.rows(role, "personal_dialogue_presented"), previous["final_views"][role]["91"])
                    or inventory(role)["player"] != previous["final_inventory"][role]):
                raise RuntimeError("Restart replayed quest output or changed progression/items")
        if stage("Alice") != 100 or stage("Bob") != 0 or held("Alice") or held("Bob"):
            raise RuntimeError("Restart did not preserve A spent / B unclaimed states")
        assert_source()
        result["checks"].append(dict(restart=True, silent=True, alice_spent=True, bob_unclaimed=True))
        take("Alice", False, "spent-restart")
        take("Bob", True, "independent-after-restart")
        if held("Alice") or stage("Alice") != 100:
            raise RuntimeError("B acquisition altered A's completed outcome")
        surrender("Bob")
        if town:
            town.clear_source("Alice")
        take("Bob", False, "bob-spent")
        reconnect("Bob")
    else:
        if any(held(r) or stage(r) or (not town and inventory(r)["player"]) for r in roles):
            raise RuntimeError("Fresh acquisition proof must start without items/progression")
        take("Alice", True, "acquired")
        if held("Bob") or stage("Bob"):
            raise RuntimeError("A acquisition changed B")
        surrender("Alice")
        take("Alice", False, "spent")
        for role in roles:
            reconnect(role)
        take("Alice", False, "spent-reconnect")
        if held("Bob") or stage("Bob"):
            raise RuntimeError("A completion/reconnect consumed B's opportunity")

    result["final_views"] = {r: {91: view(r, 91)} for r in roles}
    result["final_inventory"] = {r: inventory(r)["player"] for r in roles}
