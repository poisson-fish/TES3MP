#include "loadout.hpp"
#include "world_script_admission.hpp"
#include "content_admission.hpp"
#include <apps/openmw/mwworld/cellspaceid.hpp>
#include <components/misc/strings/lower.hpp>
#include <apps/openmw/mwclass/classes.hpp>
#include <apps/openmw/mwworld/worldmodel.hpp>
#include <apps/openmw/mwworld/cellstore.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <apps/openmw/mwdialogue/filter.hpp>
#include <apps/openmw/mwworld/class.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadbody.hpp>
#include <components/esm3/loadbsgn.hpp>
#include <components/esm3/loadcont.hpp>
#include <tes3mp/server_authentication.hpp>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>

namespace
{
    int number(std::string_view text)
    {
        int value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || end != text.data() + text.size())
            throw std::invalid_argument("Invalid coordinate/radius");
        return value;
    }

    ESM::RefId startCell(std::string_view text)
    {
        if (!text.starts_with("exterior:")) return TES3MP::Native::interiorCell(text);
        const auto split = text.find(':', 9);
        if (split == std::string_view::npos) throw std::invalid_argument("Use exterior:X:Y");
        return ESM::RefId::esm3ExteriorCell(number(text.substr(9, split - 9)), number(text.substr(split + 1)));
    }

    std::string hex(std::span<const std::byte> bytes)
    {
        std::ostringstream result;
        for (auto byte : bytes)
            result << std::hex << std::setw(2) << std::setfill('0') << unsigned(std::to_integer<uint8_t>(byte));
        return result.str();
    }

    std::string selector(ESM::RefId cell)
    {
        std::ostringstream result;
        if (const auto* exterior = cell.getIf<ESM::ESM3ExteriorCellRefId>())
            result << "exterior " << exterior->getX() << ' ' << exterior->getY();
        else result << "interior " << std::quoted(cell.getRefIdString());
        return result.str();
    }

    void write(const std::filesystem::path& path, const std::string& text)
    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        if (!output.write(text.data(), text.size()) || !output.flush())
            throw std::runtime_error("Bootstrap output failed");
    }
}

int main(int argc, char** argv)
try
{
    const bool inspectActors = argc >= 2 && std::string_view(argv[1]) == "--inspect-actors";
    const bool inspectContainers = argc >= 2 && std::string_view(argv[1]) == "--inspect-containers";
    const bool inspectCharacter = argc >= 2 && std::string_view(argv[1]) == "--inspect-character";
    const bool inspectDialogueGlobals = argc >= 2 && std::string_view(argv[1]) == "--inspect-dialogue-globals";
    if (inspectActors || inspectContainers || inspectCharacter || inspectDialogueGlobals)
    {
        if (argc != 4 || std::string_view(argv[3]).empty() || std::string_view(argv[3]).size() > 128)
            throw std::invalid_argument("Inspection requires CONFIG and a bounded cell/race selector");
        const char* arguments[]{"tes3mp_native_bootstrap", "--config", argv[2]};
        TES3MP::Native::Loadout loadout(TES3MP::Native::readLoadoutOptions(3, arguments));
        if (inspectDialogueGlobals)
        {
            MWClass::registerClasses();
            MWWorld::ManualRef actor(loadout.store(), TES3MP::Native::interiorCell(argv[3]));
            std::set<std::string> globals;
            for (const auto& dialogue : loadout.store().get<ESM::Dialogue>())
                if (dialogue.mType == ESM::Dialogue::Greeting)
                    for (const auto& info : dialogue.mInfo)
                        if (MWDialogue::Filter::matchesActor(actor.getPtr(), info))
                            for (const auto& select : info.mSelects)
                                if (select.mFunction == ESM::DialogueCondition::Function_Global)
                                {
                                    if (globals.size() >= 128 || select.mVariable.size() > 128)
                                        throw std::invalid_argument("Greeting global inspection exceeds bounds");
                                    globals.insert(select.mVariable);
                                }
            for (const auto& name : globals) std::cout << "global=" << std::quoted(name) << '\n';
            return 0;
        }
        if (inspectCharacter)
        {
            const auto* race = loadout.store().get<ESM::Race>().find(TES3MP::Native::interiorCell(argv[3]));
            if (!(race->mData.mFlags & ESM::Race::Playable))
                throw std::invalid_argument("Character inspection requires a playable race");
            size_t count = 0;
            for (const auto& part : loadout.store().get<ESM::BodyPart>())
            {
                if (part.mRace != race->mId || ESM::isFirstPersonBodyPart(part)
                    || part.mData.mType != ESM::BodyPart::MT_Skin || (part.mData.mFlags & ESM::BodyPart::BPF_NotPlayable)
                    || (part.mData.mPart != ESM::BodyPart::MP_Head && part.mData.mPart != ESM::BodyPart::MP_Hair)) continue;
                if (++count > 1024) throw std::invalid_argument("Character appearance inspection budget exceeded");
                std::cout << "part=" << std::quoted(part.mId.toString()) << " type=" << unsigned(part.mData.mPart)
                    << " male=" << !(part.mData.mFlags & ESM::BodyPart::BPF_Female) << '\n';
            }
            if (loadout.store().get<ESM::BirthSign>().getSize() > 256)
                throw std::invalid_argument("Birthsign inspection budget exceeded");
            for (const auto& sign : loadout.store().get<ESM::BirthSign>())
                std::cout << "birthsign=" << std::quoted(sign.mId.toString()) << '\n';
            return 0;
        }
        const auto cell = startCell(argv[3]);
        if (inspectContainers)
        {
            const auto containers = loadout.placedContainers(cell);
            if (containers.size() > 128) throw std::invalid_argument("Container inspection budget exceeded");
            for (const auto& container : containers)
            {
                const auto* record = loadout.store().get<ESM::Container>().find(container.mRef.mRefID);
                if (record->mInventory.mList.size() > 256)
                    throw std::invalid_argument("Container inventory inspection budget exceeded");
                std::cout << "container=" << container.mIdentity << " record=" << std::quoted(record->mId.toString())
                    << " position=" << container.mRef.mPos.pos[0] << ':' << container.mRef.mPos.pos[1] << ':' << container.mRef.mPos.pos[2];
                for (const auto& item : record->mInventory.mList)
                    std::cout << " item=" << std::quoted(item.mItem.toString()) << " count=" << item.mCount;
                std::cout << '\n';
            }
            return 0;
        }
        const auto actors = loadout.placedActors(cell);
        if (actors.size() > 128) throw std::invalid_argument("Actor inspection budget exceeded");
        for (const auto& actor : actors)
        {
            const auto* npc = loadout.store().get<ESM::NPC>().search(actor.mRef.mRefID);
            std::cout << "actor=" << actor.mIdentity << " record=" << std::quoted(actor.mRef.mRefID.toString())
                << " scripted=" << actor.mScripted << " leveled=" << actor.mLeveled
                << " position=" << actor.mRef.mPos.pos[0] << ':' << actor.mRef.mPos.pos[1] << ':' << actor.mRef.mPos.pos[2];
            if (npc) std::cout << " name=" << std::quoted(npc->mName) << " script=" << std::quoted(npc->mScript.toString())
                << " ai_packages=" << npc->mAiPackage.mList.size();
            if (npc) for (const auto& package : npc->mAiPackage.mList)
            {
                if (package.mType == ESM::AI_Wander) std::cout << " wander_distance=" << package.mWander.mDistance;
                if (package.mType == ESM::AI_Travel) std::cout << " travel=1";
            }
            std::cout << '\n';
        }
        const bool allowAdmittedLua = !loadout.store().getLuaScriptsCfg().mScripts.empty();
        for (const auto& door : loadout.teleportDoors(cell, std::span<const ESM::RefId>{}, allowAdmittedLua))
            std::cout << "door=" << door.mIdentity << " record=" << std::quoted(door.mRef.mRefID.toString())
                << " destination=" << std::quoted(door.mDestination.toString())
                << " position=" << door.mRef.mPos.pos[0] << ':' << door.mRef.mPos.pos[1] << ':' << door.mRef.mPos.pos[2]
                << " arrival=" << door.mRef.mDoorDest.pos[0] << ':' << door.mRef.mDoorDest.pos[1] << ':' << door.mRef.mDoorDest.pos[2]
                << " arrival_yaw=" << door.mRef.mDoorDest.rot[2] << '\n';
        return 0;
    }
    const bool inspectArea = argc >= 2 && std::string_view(argv[1]) == "--inspect-area";
    const bool listCells = argc >= 2 && std::string_view(argv[1]) == "--list-cells";
    if ((listCells && argc != 4) || (inspectArea && argc != 4 && argc != 5))
        throw std::invalid_argument("Invalid inspection arguments; see --help");
    if (listCells || inspectArea)
    {
        const std::string query = Misc::StringUtils::lowerCase(std::string(argv[3]));
        if (query.empty() || query.size() > 128) throw std::invalid_argument("Cell filter must contain 1..128 bytes");
        const char* arguments[]{"tes3mp_native_bootstrap", "--config", argv[2]};
        TES3MP::Native::Loadout loadout(TES3MP::Native::readLoadoutOptions(3, arguments));
        const auto& cells = loadout.store().get<ESM::Cell>();
        if (cells.getSize() > 65536) throw std::invalid_argument("Native cell catalog budget exceeded");
        std::vector<ESM::RefId> matches;
        if (inspectArea)
        {
            const int radius = argc == 5 ? number(argv[4]) : 1;
            if (radius < 0 || radius > 64) throw std::invalid_argument("Exterior radius outside bounds");
            const bool allowAdmittedLua = !loadout.store().getLuaScriptsCfg().mScripts.empty();
            matches = loadout.playerAreas(startCell(argv[3]), unsigned(radius), 65536, true, allowAdmittedLua);
        }
        else
        {
            for (size_t i = 0; i < cells.getSize(); ++i)
            {
                const auto* cell = cells.at(i);
                if (Misc::StringUtils::lowerCase(cell->mName).find(query) != std::string::npos)
                    matches.push_back(cell->mId);
            }
            std::sort(matches.begin(), matches.end());
        }
        MWClass::registerClasses();
        MWWorld::WorldModel world(loadout.store(), loadout.readers(), 1);
        Misc::Rng::Generator rng{0};
        const size_t shown = std::min<size_t>(matches.size(), inspectArea ? 256 : 64);
        for (size_t i = 0; i < shown; ++i)
        {
            const auto* cell = world.getCell(matches[i]).getCell();
            std::cout << selector(matches[i]) << " name=" << std::quoted(std::string(cell->getDisplayName()))
                << " region=" << cell->getRegion();
            try
            {
                const auto containers = loadout.placedContainers(matches[i]);
                if (!inspectArea) rng = Misc::Rng::Generator{0};
                std::vector<TES3MP::Native::ActorSpawnSelection> spawns;
                const auto actors = loadout.resolveActors(matches[i], 128, 1, rng, spawns);
                const auto items = loadout.placedItems(matches[i], 192);
                const auto unsupported = std::ranges::count_if(containers, [](const auto& ref) {
                    return ref.mScripted || ref.mRef.mIsLocked || !ref.mRef.mTrap.empty();
                });
                std::cout << " containers=" << containers.size() << " unavailable=" << unsupported
                    << " actors=" << actors.size() << " leveled=" << spawns.size() << " ground=" << items.size();
                if (inspectArea)
                    std::cout << " doors=" << loadout.ordinaryDoors(matches[i], 128, !loadout.store().getLuaScriptsCfg().mScripts.empty()).size()
                        << " teleports=" << loadout.teleportDoors(matches[i], matches, !loadout.store().getLuaScriptsCfg().mScripts.empty()).size();
                size_t scripted = 0, references = 0;
                std::set<std::string> scripts;
                world.getCell(matches[i]).forEach([&](const MWWorld::Ptr& ptr) {
                    if (++references > 8192) throw std::invalid_argument("Scene reference budget exceeded");
                    if (!ptr.getRefData().isEnabled() || ptr.getRefData().isDeletedByContentFile()) return true;
                    const auto script = ptr.getClass().getScript(ptr);
                    if (!script.empty())
                    {
                        ++scripted;
                        if (scripts.size() < 3) scripts.insert(script.toString());
                    }
                    return true;
                });
                std::cout << " scene_scripts=" << scripted;
                for (const auto& script : scripts) std::cout << ' ' << std::quoted(script);
            }
            catch (const std::exception& error) { std::cout << " unavailable=" << std::quoted(error.what()); }
            std::cout << '\n';
        }
        std::cout << "Matched " << matches.size() << " cells; " << shown << " shown\n";
        if (inspectArea) std::cout << "Read-only inspection at level 1, seed 0; runtime startup is still required.\n";
        return 0;
    }
    if (argc < 8 || argc > 29)
    {
        std::cout << "tes3mp_native_bootstrap OPENMW_CONFIG_DIR NEW_OUTPUT_DIR START PLAYER_ACTOR RADIUS SPAWN_X:SPAWN_Y:SPAWN_Z NAV_SETTINGS [player-physics|town] [shared_script RECORD globals COUNT GLOBAL...]\n"
            "tes3mp_native_bootstrap --list-cells OPENMW_CONFIG_DIR NAME_FILTER (at most 64 results)\n"
            "tes3mp_native_bootstrap --inspect-area OPENMW_CONFIG_DIR START [RADIUS] (all connected areas)\n"
            "tes3mp_native_bootstrap --inspect-actors OPENMW_CONFIG_DIR CELL (placements and supported exits)\n"
            "tes3mp_native_bootstrap --inspect-containers OPENMW_CONFIG_DIR CELL (authored stacks and placements)\n"
            "tes3mp_native_bootstrap --inspect-character OPENMW_CONFIG_DIR RACE (playable head/hair records)\n"
            "START is an interior name or exterior:X:Y; RADIUS is 'auto' (open-world), 0..64, or 'single'.\n"
            "Outputs canonical native-runtime-1 and matching server/client content settings.\n"
            "NAV_SETTINGS binds authoritative player physics, character creation, and NPC simulation.\n"
            "town enables authored AI routines and the stock town dialogue catalogue.\n"
            "shared_script optionally binds a shared world script with 0..16 owned globals.\n";
        return argc == 2 && std::string_view(argv[1]) == "--help" ? 0 : 2;
    }
    const auto config = std::filesystem::absolute(std::filesystem::u8path(argv[1]));
    const auto output = std::filesystem::absolute(std::filesystem::u8path(argv[2]));
    if (std::filesystem::exists(output)) throw std::invalid_argument("Bootstrap output directory already exists");
    const bool openWorld = std::string_view(argv[5]) == "auto";
    const bool singleCell = std::string_view(argv[5]) == "single";
    const int radius = (openWorld || singleCell) ? 0 : number(argv[5]);
    if (radius < 0 || radius > 64) throw std::invalid_argument("Exterior radius outside bounds");
    const auto start = startCell(argv[3]);
    TES3MP::Native::validateCell(start);
    const std::string configArgument = config.string();
    const char* arguments[]{"tes3mp_native_bootstrap", "--config", configArgument.c_str()};
    TES3MP::Native::Loadout loadout(TES3MP::Native::readLoadoutOptions(3, arguments));
    const auto playerActor = TES3MP::Native::interiorCell(argv[4]);
    loadout.store().get<ESM::NPC>().find(playerActor);

    const auto navigationSettings = std::filesystem::absolute(std::filesystem::u8path(argv[7]));
    if (!std::filesystem::is_regular_file(navigationSettings))
        throw std::invalid_argument("Canonical runtime requires existing NAV_SETTINGS");

    int nextArg = 8;
    bool authoredAi = false;
    if (nextArg < argc && (std::string_view(argv[nextArg]) == "town"
            || std::string_view(argv[nextArg]) == "player-physics"))
    {
        authoredAi = std::string_view(argv[nextArg]) == "town";
        ++nextArg;
    }
    ESM::RefId sharedScript;
    std::vector<ESM::RefId> sharedGlobals;
    if (nextArg < argc)
    {
        if (argc < nextArg + 4 || std::string_view(argv[nextArg]) != "shared_script"
            || std::string_view(argv[nextArg + 2]) != "globals")
            throw std::invalid_argument("Invalid bootstrap trailing option");
        const int count = number(argv[nextArg + 3]);
        if (count < 0 || count > int(MWScript::WorldScript::MaximumGlobals) || argc != nextArg + 4 + count)
            throw std::invalid_argument("Shared globals require an exact bounded count");
        const auto record = [](std::string_view name) {
            if (name.empty() || name.size() > MWScript::WorldScript::MaximumNameBytes)
                throw std::invalid_argument("Shared record name outside bounds");
            return TES3MP::Native::interiorCell(name);
        };
        sharedScript = record(argv[nextArg + 1]);
        for (int i = 0; i < count; ++i) sharedGlobals.push_back(record(argv[nextArg + 4 + i]));
    }

    const bool allowAdmittedLua = !loadout.store().getLuaScriptsCfg().mScripts.empty();
    const auto cells = (openWorld || singleCell)
        ? std::vector{start}
        : loadout.playerAreas(start, unsigned(radius), 65536, !authoredAi, allowAdmittedLua);
    std::optional<ESM::Position> spawnPosition;
    {
        std::string point = argv[6];
        std::ranges::replace(point, ':', ' ');
        std::istringstream input(point);
        ESM::Position position{};
        if (!(input >> position.pos[0] >> position.pos[1] >> position.pos[2]) || !(input >> std::ws).eof())
            throw std::invalid_argument("Spawn must contain three OpenMW coordinates");
        spawnPosition = position;
    }
    spawnPosition = loadout.playerSpawn(start, cells, spawnPosition, allowAdmittedLua);

    constexpr const char* version = "native-runtime-1";
    std::ostringstream material;
    material << version << '\n' << (openWorld ? "open-world\n" : "") << loadout.contentFingerprint() << '\n' << playerActor << '\n';
    if (authoredAi) material << "authored-ai\n";
    material << navigationSettings.string() << '\n';
    if (!openWorld)
        for (const auto& cell : cells) material << selector(cell) << '\n';
    auto crypto = TES3MP::makeProductionCredentialCrypto();
    if (!crypto) throw std::runtime_error("Content identity unavailable");
    if (!sharedScript.empty())
    {
        TES3MP::Native::admitSharedWorldScript(loadout, sharedScript, sharedGlobals, *crypto);
        material << "shared_script " << sharedScript << '\n';
        for (const auto& global : sharedGlobals) material << global << '\n';
    }
    TES3MP::CredentialDigest digest;
    const auto input = material.str();
    if (!crypto->sha256(std::as_bytes(std::span(input)), digest))
        throw std::runtime_error("Content identity unavailable");
    const auto manifest = hex(digest.bytes);

    std::ostringstream spaces, allowed, mappings, native, server, client;
    native << version << "\nmanifest " << manifest << "\nconfig " << std::quoted(config.string())
        << "\nplayers auto\nactors " << std::quoted(std::string(playerActor.getRefIdString())) << "\nloot 1 0\n";
    std::string spawn;
    uint64_t appearance = 2;
    if (openWorld)
    {
        if (const auto* exterior = start.getIf<ESM::ESM3ExteriorCellRefId>())
            spawn = "exterior:" + std::to_string(MWWorld::DefaultExteriorCellSpaceId) + ':'
                + std::to_string(exterior->getX()) + ':' + std::to_string(exterior->getY());
        else
        {
            const auto interiorSpaces = MWWorld::interiorCellSpaces(loadout.store());
            const uint64_t spaceId = MWWorld::interiorCellSpaceId(start);
            if (!interiorSpaces.contains(spaceId))
                throw std::invalid_argument("Start interior cell absent from ESM store");
            spawn = "interior:" + std::to_string(spaceId);
        }
        native << selector(start) << "\ndoors auto\ncell " << spawn << "\nareas auto\n";
    }
    else
    {
        const bool exteriors = std::ranges::any_of(cells, [](const auto& cell) { return cell.template is<ESM::ESM3ExteriorCellRefId>(); });
        bool haveSpace = false;
        uint64_t nextInterior = exteriors ? 2 : 1;
        if (exteriors)
        {
            spaces << "exterior:1"; haveSpace = true;
            mappings << "tes3mp-content-cell-space-map=1=" << ESM::Cell::sDefaultWorldspaceId.getValue() << '\n';
        }
        for (size_t i = 0; i < cells.size(); ++i)
        {
            const auto& cell = cells[i];
            std::ostringstream wire;
            if (const auto* exterior = cell.getIf<ESM::ESM3ExteriorCellRefId>())
                wire << "exterior:1:" << exterior->getX() << ':' << exterior->getY();
            else
            {
                if (haveSpace) spaces << ';';
                spaces << "interior:" << nextInterior; haveSpace = true;
                mappings << "tes3mp-content-cell-space-map=" << nextInterior << '=' << cell.getRefIdString() << '\n';
                wire << "interior:" << nextInterior++;
            }
            if (i) allowed << ';'; else spawn = wire.str();
            allowed << wire.str();
            native << selector(cell) << '\n';
            if (!i) native << "doors auto\n";
            native << "cell " << wire.str() << '\n';
            if (!i) native << "areas " << cells.size() << '\n';
        }
        appearance = nextInterior;
    }
    native << "actors auto " << std::quoted(navigationSettings.string()) << "\nrespawn 27000\n";
    if (authoredAi) native << "authored_ai 1\nstories auto\n";
    if (!sharedScript.empty())
    {
        native << "shared_script " << std::quoted(std::string(sharedScript.getRefIdString())) << " globals " << sharedGlobals.size();
        for (const auto& global : sharedGlobals) native << ' ' << std::quoted(std::string(global.getRefIdString()));
        native << '\n';
    }
    if (openWorld)
    {
        server << "content_manifest_id=" << manifest << "\nworld_mode=open\ncell_spaces=auto\nallowed_cells=auto"
            << "\nspawn_cell=" << spawn << "\nspawn_positions=" << std::llround(double(spawnPosition->pos[0]) * 1024) << ':'
            << std::llround(double(spawnPosition->pos[1]) * 1024) << ':' << std::llround(double(spawnPosition->pos[2]) * 1024)
            << "\ndefault_appearance_id=" << appearance
            << "\nmovement_profile=sneak:1024;walk:4097;run:8192;jump:4096\nnative_inventory_file=native.txt\n";
        client << "tes3mp-content-manifest-id=" << manifest << "\ntes3mp-content-cell-spaces=auto"
            << "\ntes3mp-content-allowed-cells=auto\n"
            << "tes3mp-content-appearance-id=" << appearance << '\n'
            << "tes3mp-content-appearance-record=" << playerActor.getRefIdString() << '\n';
    }
    else
    {
        server << "content_manifest_id=" << manifest << "\ncell_spaces=" << spaces.str() << "\nallowed_cells=" << allowed.str()
            << "\nspawn_cell=" << spawn << "\nspawn_positions=" << std::llround(double(spawnPosition->pos[0]) * 1024) << ':'
            << std::llround(double(spawnPosition->pos[1]) * 1024) << ':' << std::llround(double(spawnPosition->pos[2]) * 1024)
            << "\ndefault_appearance_id=" << appearance
            << "\nmovement_profile=sneak:1024;walk:4097;run:8192;jump:4096\nnative_inventory_file=native.txt\n";
        client << "tes3mp-content-manifest-id=" << manifest << "\ntes3mp-content-cell-spaces=" << spaces.str()
            << "\ntes3mp-content-allowed-cells=" << allowed.str() << '\n' << mappings.str()
            << "tes3mp-content-appearance-id=" << appearance << '\n'
            << "tes3mp-content-appearance-record=" << playerActor.getRefIdString() << '\n';
        if (authoredAi)
        {
            std::vector<TES3MP::Native::BoundNpcPlacement> npcs;
            std::vector<TES3MP::Native::BoundContainerPlacement> containers;
            std::vector<TES3MP::Native::BoundActivatorPlacement> activators;
            for (const auto& cell : cells)
            {
                for (const auto& actor : loadout.placedActors(cell))
                    if (!actor.mLeveled)
                        if (const auto* npc = loadout.store().get<ESM::NPC>().search(actor.mRef.mRefID))
                            npcs.push_back({actor.mIdentity, actor.mRef.mRefID, cell,
                                npc->mNpdtType != ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS && npc->mNpdt.mHealth <= 0});
                for (const auto& container : loadout.placedContainers(cell))
                    containers.push_back({container.mIdentity, container.mRef.mRefID, cell,
                        container.mRef.mIsLocked, !container.mRef.mTrap.empty(), !container.mRef.mKey.empty(), container.mLeveled});
                for (const auto& act : loadout.placedActivators(cell))
                    activators.push_back({act.mIdentity, act.mRef.mRefID, cell});
            }
            const auto admitted = TES3MP::Native::discoverAdmittedStories(
                loadout.store(), loadout.contentFingerprint(), npcs, containers, sharedScript, *crypto,
                [&loadout](ESM::RefId cell, uint64_t refId) {
                    try { loadout.validateDisableEncounter(cell, refId); return true; }
                    catch (const std::exception&) { return false; }
                },
                TES3MP::Native::AdmittedContentStories::AutoStoryIdBase, {}, activators, openWorld);
            for (uint64_t placement : admitted.scriptedContainerPlacements)
                client << "tes3mp-content-interactive-object-map=" << placement << '=' << (placement & 0xffffffffu) << '\n';
        }
    }
    auto staging = output; staging += ".pending";
    if (!std::filesystem::create_directory(staging)) throw std::runtime_error("Bootstrap staging directory already exists");
    try
    {
        write(staging / "native.txt", native.str()); write(staging / "server-content.cfg", server.str());
        write(staging / "client-content.cfg", client.str()); write(staging / "manifest.txt", manifest + '\n');
        if (std::filesystem::exists(output)) throw std::runtime_error("Bootstrap output appeared during export");
        std::filesystem::rename(staging, output);
    }
    catch (...)
    {
        std::error_code ignored;
        std::filesystem::remove_all(staging, ignored);
        throw;
    }
    std::cout << "Exported " << (openWorld ? std::string("open-world") : std::to_string(cells.size()) + " native areas")
        << " to " << output.string() << '\n';
    return 0;
}
catch (const std::exception& error)
{
    std::cerr << "Native bootstrap failed: " << error.what() << '\n';
    return 1;
}
