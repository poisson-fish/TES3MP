"""Rendered stock stump activation and silent recovery of the lookout journal."""

from native_town_ring_capture import TownNavigation


def verify_lookout(result, previous, stump, evidence, command, wait, view, screenshot):
    roles = ("Alice", "Bob")
    story = 93
    record = "flora_treestump_unique"
    stump_x, stump_y = -12744.6, -70973.7
    approach = (-12685, -71020, -330)
    navigation = TownNavigation(result, command, wait, screenshot)
    wait(lambda: all(view(role, story) for role in roles), "both lookout journals presented")

    def journal(role):
        row = view(role, story)
        if len(row["quests"]) != 1 or row["quests"][0]["topic"].casefold() != "ms_lookout":
            raise RuntimeError(f"{role} is missing the lookout quest")
        return row["quests"][0]["index"], row["journal_entries"]

    def split(alice, bob, phase):
        for role, stage in zip(roles, (alice, bob)):
            index, entries = journal(role)
            if index != stage or len(entries) != int(stage == 40):
                raise RuntimeError(f"{role} lookout journal differs from stage {stage} in {phase}")
            if entries and (entries[0]["topic"].casefold() != "ms_lookout" or not entries[0]["text"]):
                raise RuntimeError(f"{role} is missing the authored stump journal text")
        result["checks"].append(dict(phase=phase, placement=stump, Alice=alice, Bob=bob))

    def activate(role):
        navigation.move(role, lambda: approach, "submerged stump approach", 40)
        for x in (stump_x, stump_x - 40, stump_x + 30):
            for z in (-260, -300, -220, -330, -180):
                command(role, f"facepoint {x} {stump_y} {z}")
                observed = command(role, "observe")
                if observed["focus"].casefold() == record and observed["authority_cell"] == observed["baseline_cell"] == 1:
                    break
            else:
                continue
            break
        else:
            screenshot(role, "stump-focus-blocked")
            raise RuntimeError(f"{role} could not focus the authored stump")
        screenshot(role, "stump")
        command(role, f'activate "{record}"')
        wait(lambda: journal(role)[0] == 40, role + " committed the stock stump journal entry")
        navigation.dismiss_notices(role)
        command(role, "journal")
        screenshot(role, "journal-stage-40")
        command(role, "close")

    for role in roles:
        navigation.dismiss_notices(role)
        command(role, "close")
    if previous:
        if not previous.get("town_lookout"):
            raise RuntimeError("Restart requires the lookout stump capture")
        for role in roles:
            old = previous["final_views"][role]
            rows = [row for row in evidence.rows(role, "personal_dialogue_presented") if row["story"] == story]
            if not rows or any(row["messages"] or row["response"]
                    or any(row[key] != old[key] for key in ("quests", "journal_entries", "revision", "command"))
                    for row in rows):
                raise RuntimeError(f"{role} lookout recovery changed or replayed the committed journal")
        split(40, 20, "restart")
        command("Alice", "journal")
        screenshot("Alice", "journal-recovered")
        command("Alice", "close")
        activate("Bob")
        split(40, 40, "Bob independently activated the stump")
        if journal("Alice")[1] != previous["final_views"]["Alice"]["journal_entries"]:
            raise RuntimeError("Bob's activation changed Alice's committed entry")
    else:
        split(20, 20, "post-lookout checkpoint")
        activate("Alice")
        split(40, 20, "Alice activated the stump")
        navigation.move("Alice", lambda: (-12550, -71130, -220), "clear-stump-approach", 65)
    result["final_views"] = {role: view(role, story) for role in roles}
