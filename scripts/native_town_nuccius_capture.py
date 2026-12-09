"""Rendered Darvame dialogue, Nuccius purchase and private town departure."""

from native_combat_families_capture import record_id
from native_town_ring_capture import TownNavigation


def verify_nuccius(result, previous, evidence, command, wait, view, screenshot, latest):
    roles = ("Alice", "Bob")
    darvame, nuccius = 9223372036855046556, 9223372036854904770
    gold, ring = ((record_id(name) & 0x3fffffffffffffff) | 0x8000000000000000
                  for name in ("gold_001", "nuccius_ring"))
    navigation = TownNavigation(result, command, wait, screenshot)
    def discover_story(role, topic):
        for row in reversed(evidence.rows(role, "personal_dialogue_presented")):
            if any(t.casefold() == topic for t in row.get("topics", ())):
                return row["story"]
        return None

    wait(lambda: all(discover_story(role, "ring") and discover_story(role, "vodunius nuccius") for role in roles),
         "both town story banks for both characters")
    ring_story = discover_story("Alice", "ring")
    nuccius_story = discover_story("Alice", "vodunius nuccius")
    stories = (ring_story, nuccius_story)
    for role in roles:
        navigation.dismiss_notices(role)
        command(role, "close")

    def inventory(role):
        return latest(role, "traversal_inventory")["player"]

    def count(role, item):
        return sum(stack["count"] for stack in inventory(role) if stack["item"] == item)

    def journal(role):
        return view(role, nuccius_story)["quests"]

    def pose(role, placement):
        sample = next(row for row in reversed(evidence.rows(role, "native_actor_pose"))
                      if row["placement"] == placement)
        return sample["x"], sample["y"], sample["z"]

    def present(role, expected, label):
        def observe():
            row = command(role, "observe")
            return row if (row["authority_cell"] == row["baseline_cell"] == 1
                           and ("vodunius nuccius" in row["rendered_npcs"]) == expected) else None

        observed = wait(observe, f"{role} {label}")
        result["checks"].append(dict(role=role, phase=label, exterior=observed["cell"],
                                     placement=nuccius, rendered=expected))

    def silent(role, rows, old):
        for story in stories:
            updates = [row for row in rows if row["story"] == story]
            if not updates or any(row["response"] or row["messages"]
                    or any(row[key] != old[story][key] for key in ("speaker", "life", "revision", "command",
                                                                 "topic", "quests", "choices"))
                    for row in updates):
                raise RuntimeError(f"{role} replayed dialogue or changed progress on recovery")

    def buy(role):
        old_ring_bank = view(role, ring_story)
        wait(lambda: any(row["placement"] == darvame for row in evidence.rows(role, "native_actor_pose")),
             role + " received Darvame's placement")
        navigation.move(role, lambda: (-8536, -69863, 839), "silt-strider ramp", 65)
        navigation.move(role, lambda: pose(role, darvame), "Darvame", 160)
        command(role, 'dialoguestart "darvame hleran"')
        command(role, f'dialoguetopic "vodunius nuccius (story {nuccius_story})"')
        helper = wait(lambda: (row if (row := view(role, nuccius_story))["speaker"] == darvame
                      and any(q["topic"].lower() == "ms_nuccius" and q["index"] == 1 for q in row["quests"])
                      else None), role + " Darvame wrote the Nuccius journal")
        screenshot(role, "darvame")
        command(role, "dialogueclose")
        # Follow the authored pathgrid from the raised silt-strider landing
        # to the town street. The direct line crosses houses and steep terrain.
        for point in ((-8536, -69863, 839), (-8398, -69510, 697), (-8358, -69248, 584),
                      (-9032, -69059, 500), (-10010, -68678, 95), (-10789, -68507, 149),
                      (-11276, -68223, 301), (-11400, -68566, 227), (-11391, -69146, 215),
                      (-11397, -69805, 216), (-11071, -70338, 265), (-11129, -70677, 239)):
            navigation.move(role, lambda: point, "silt-strider to town path", 80)
        navigation.move(role, lambda: pose(role, nuccius), "Nuccius", 160)
        command(role, 'facenpc "vodunius nuccius"')
        command(role, 'dialoguestart "vodunius nuccius"')
        command(role, f'dialoguetopic "vodunius nuccius (story {nuccius_story})"')
        offer = wait(lambda: (row if (row := view(role, nuccius_story))["speaker"] == nuccius
                     and {choice["id"] for choice in row["choices"]} == {1, 3} else None),
                     role + " Nuccius offered the stock purchase")
        screenshot(role, "purchase-choice")
        command(role, "dialoguechoice 1")
        completed = wait(lambda: (row if (row := view(role, nuccius_story))["speaker"] == nuccius
                         and any(q["topic"].lower() == "ms_nuccius" and q["index"] == 100
                                 for q in row["quests"])
                         and not row["choices"] and count(role, gold) == 0 and count(role, ring) == 1 else None),
                         role + " bought Nuccius's ring for 100 gold")
        if any(view(role, ring_story)[k] != old_ring_bank[k] for k in ("revision", "command", "quests", "choices")):
            raise RuntimeError("Nuccius dialogue changed the Fargoth bank")
        screenshot(role, "purchase-complete")
        command(role, "dialogueclose")
        navigation.dismiss_notices(role)
        command(role, "journal")
        screenshot(role, "journal")
        command(role, "close")
        result["checks"].append(dict(role=role, helper=helper["speaker"], speaker=completed["speaker"],
                                     life=offer["life"], journal=100, gold_paid=100, rings_received=1))
        return offer["life"]

    if previous:
        if not previous.get("town_nuccius"):
            raise RuntimeError("Restart requires the town departure capture")
        for role in roles:
            old = {int(story): row for story, row in previous["final_views"][role].items()}
            silent(role, evidence.rows(role, "personal_dialogue_presented"), old)
            if inventory(role) != previous["final_inventory"][role]:
                raise RuntimeError("Restart changed the committed inventories")
        present("Bob", True, "retained Nuccius after restart")
        present("Alice", False, "departure survived restart")
        screenshot("Alice", "after-restart")
        alice_quest, alice_inventory = journal("Alice"), inventory("Alice")
        if buy("Bob") != previous["source_life"]:
            raise RuntimeError("Bob did not meet the original Nuccius life")
        if journal("Alice") != alice_quest or inventory("Alice") != alice_inventory:
            raise RuntimeError("Bob's purchase changed Alice's outcome")
        present("Alice", False, "departure survived Bob's completion")
    else:
        for role in roles:
            present(role, True, "saw the authored Nuccius placement")
            if journal(role) or count(role, gold) != 100 or count(role, ring):
                raise RuntimeError("Expected a fresh town bank and 100 starting gold per character")
        result["source_life"] = buy("Alice")
        tick = latest("Alice", "native_player_sample")["tick"]
        wait(lambda: latest("Alice", "native_player_sample")["tick"] >= tick + 30,
             "one second of authoritative ticks after purchase")
        present("Alice", True, "Nuccius still present before cell change")
        for point in ((-11129, -70677, 239), (-11071, -70338, 265), (-11545, -70122, 218),
                      (-11618, -70402, 226), (-11857, -70385, 331), (-12414, -70408, 331),
                      (-12435, -69970, 331)):
            navigation.move("Alice", lambda: point, "tradehouse path", 65)
        navigation.door("Alice", "ex_common_door_01", (-12295.5, -70033.1, 444.112), 3)
        navigation.door("Alice", "ex_nord_door_01", (-272.387, 110.487, 240), 1)
        present("Alice", False, "Nuccius departed after cell change")
        present("Bob", True, "still saw Nuccius after Alice's cell change")
        screenshot("Alice", "after-departure")

        role = "Alice"
        old = {story: view(role, story) for story in stories}
        old_inventory = inventory(role)
        starts = len(evidence.rows(role, "personal_dialogue_presented"))
        statuses = len(evidence.rows(role, "phase8_desktop_status"))
        command(role, "disconnectbrief")
        wait(lambda: any(row["status"] == "resumed"
                         for row in evidence.rows(role, "phase8_desktop_status")[statuses:]),
             "Alice reconnected", 60)
        wait(lambda: all(view(role, story)["generation"] > old[story]["generation"] for story in old),
             "Alice recovered both town banks")
        silent(role, evidence.rows(role, "personal_dialogue_presented")[starts:], old)
        if inventory(role) != old_inventory or journal("Bob") or count("Bob", ring) or count("Bob", gold) != 100:
            raise RuntimeError("Alice's departure/reconnect changed either character's outcome")
        present(role, False, "departure survived reconnect")
        present("Bob", True, "still saw Nuccius after Alice's reconnect")
        screenshot(role, "after-reconnect")

    result["final_views"] = {role: {story: view(role, story) for story in stories} for role in roles}
    result["final_inventory"] = {role: inventory(role) for role in roles}
