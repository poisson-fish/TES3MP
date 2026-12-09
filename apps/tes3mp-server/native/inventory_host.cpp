#include <apps/openmw/mwworld/intervention.hpp>
#include "inventory_host.hpp"
#include "character_construction.hpp"
#include "placement_scene.hpp"
#include "inventory_service.hpp"
#include "loadout.hpp"
#include "environment.hpp"
#include "actor_campaign.hpp"
#include "actor_processing_regions.hpp"
#include "world_script_admission.hpp"
#include "content_admission.hpp"
#include "lua_runtime.hpp"
#include <apps/openmw/mwworld/inventoryrecordid.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <apps/openmw/mwworld/class.hpp>
#include <apps/openmw/mwworld/placedrefid.hpp>
#include <apps/openmw/mwdialogue/filter.hpp>
#include <apps/openmw/mwclass/classes.hpp>
#include <components/debug/debuglog.hpp>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <numbers>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TES3MP::Native
{
    namespace
    {
        std::string readDescriptor(const std::filesystem::path& path)
        {
            std::ifstream input(path, std::ios::binary | std::ios::ate);
            const auto size = input.tellg();
            if (size <= 0 || size > 4 * 1024 * 1024)
                throw std::invalid_argument("Native inventory descriptor unavailable or oversized");
            std::string text(static_cast<size_t>(size), '\0');
            input.seekg(0);
            if (!input.read(text.data(), size))
                throw std::invalid_argument("Native inventory descriptor read failed");
            return text;
        }

        struct Startup
        {
            struct StartingRecord { ESM::RefId record; uint32_t count; std::optional<uint8_t> slot; };
            struct PersonalRecord
            {
                uint64_t story = 0;
                ESM::RefId script;
                std::vector<ESM::RefId> globals;
                std::vector<std::pair<ESM::RefId, bool>> bank;
                std::vector<ESM::RefId> dialogues;
            };

            std::string text;
            LoadoutOptions options;
            InventoryServiceBinding binding;
            std::vector<std::pair<ESM::RefId, CellId>> cells;
            std::string navSettings;
            std::vector<StartingRecord> startingItems;
            ESM::RefId sharedScript;
            std::vector<ESM::RefId> sharedGlobals;
            std::vector<PersonalRecord> personalScripts;
            bool autoStories = false;
        };

        Startup startup(const std::filesystem::path& path, const ContentManifest& manifest,
            const PlayerIdentityRegistry& players)
        {
            if (Log::sMinDebugLevel > Debug::Info)
                Log::sMinDebugLevel = Debug::Info;
            auto text = readDescriptor(path);
            std::istringstream in(text);
            const auto key = [&](const char* expected) {
                std::string word;
                if (!(in >> word) || word != expected)
                    throw std::invalid_argument("Native runtime descriptor field/order invalid");
            };
            const auto record = [&]() {
                std::string name;
                if (!(in >> std::quoted(name)) || name.empty() || name.size() > 256
                    || name.find_first_of("\r\n\t") != std::string::npos)
                    throw std::invalid_argument("Native runtime record ID invalid");
                return ESM::RefId::stringRefId(name);
            };
            std::string version;
            in >> version;
            if (version != "native-runtime-1")
                throw std::invalid_argument("Native runtime descriptor version incompatible (expected native-runtime-1)");

            key("manifest");
            std::string identity;
            in >> identity;
            if (ContentManifestId::fromHex(identity) != manifest.id())
                throw std::invalid_argument("Native runtime descriptor is not bound to the authenticated manifest");

            key("config");
            std::string config;
            in >> std::quoted(config);
            if (config.empty() || config.size() > 1024)
                throw std::invalid_argument("Native loadout configuration path invalid");
            auto configPath = std::filesystem::u8path(config);
            if (configPath.is_relative()) configPath = path.parent_path() / configPath;
            const auto configArgument = configPath.string();
            const char* arguments[]{"tes3mp_server", "--config", configArgument.c_str()};
            auto options = readLoadoutOptions(3, arguments);

            key("players");
            std::vector<PlayerId> playerIds;
            {
                std::string token;
                if (!(in >> token))
                    throw std::invalid_argument("Native runtime players declaration missing");
                if (token == "auto")
                {
                    for (const auto& registered : players.records())
                        if (registered.claim.contentManifest == manifest.id())
                            playerIds.push_back(registered.claim.player);
                    std::ranges::sort(playerIds);
                    if (playerIds.empty() || playerIds.size() > MaximumCanonicalPlayerEntities)
                        throw std::invalid_argument("Native runtime requires 1..256 registered players for manifest");
                }
                else
                {
                    size_t count = 0;
                    const auto [end, ec] = std::from_chars(token.data(), token.data() + token.size(), count);
                    if (ec != std::errc{} || end != token.data() + token.size()
                        || !count || count > MaximumCanonicalPlayerEntities)
                        throw std::invalid_argument("Native runtime player count outside bounds");
                    playerIds.reserve(count);
                    std::set<PlayerId> unique;
                    for (size_t i = 0; i < count; ++i)
                    {
                        uint64_t raw = 0;
                        in >> raw;
                        const auto player = PlayerId::fromValue(raw);
                        if (!in || !player || !unique.insert(*player).second)
                            throw std::invalid_argument("Native runtime requires distinct stable player IDs");
                        playerIds.push_back(*player);
                    }
                }
            }
            const size_t playerCount = playerIds.size();
            std::string registration;
            for (auto player : playerIds)
            {
                if (!players.characterProfile(player))
                    throw std::invalid_argument("Native actor binding requires registered players");
                const auto registered = std::ranges::find_if(players.records(),
                    [player](const auto& value) { return value.claim.player == player; });
                if (registered == players.records().end() || registered->claim.contentManifest != manifest.id())
                    throw std::invalid_argument("Native player binding belongs to another content manifest");
                registration += "\nregistered-binding " + std::to_string(player.value()) + " "
                    + std::to_string(registered->claim.entity.value()) + " " + std::to_string(registered->claim.appearance.value());
            }

            key("actors");
            std::vector<ESM::RefId> actorBases;
            actorBases.reserve(playerCount);
            in >> std::ws;
            if (in.peek() == '"')
            {
                const auto base = record();
                actorBases.assign(playerCount, base);
            }
            else
            {
                size_t actorCount = 0;
                in >> actorCount;
                if (!in || actorCount != playerCount)
                    throw std::invalid_argument("Native runtime actor count must match player count");
                for (size_t i = 0; i < actorCount; ++i) actorBases.push_back(record());
            }
            key("loot");
            int lootLevel = 0;
            uint64_t lootSeed = 0;
            in >> lootLevel >> lootSeed;
            if (!in || lootLevel < 1 || lootLevel > 1000 || lootSeed > UINT32_MAX)
                throw std::invalid_argument("Native loot level or seed invalid");

            const auto readCell = [&]() {
                std::string kind;
                in >> kind;
                if (kind == "interior")
                {
                    std::string name;
                    in >> std::quoted(name);
                    return interiorCell(name);
                }
                if (kind == "exterior")
                {
                    int64_t x = 0, y = 0;
                    in >> x >> y;
                    if (!in || x < -32768 || x > 32767 || y < -32768 || y > 32767)
                        throw std::invalid_argument("Native exterior coordinates outside supported bounds");
                    return ESM::RefId::esm3ExteriorCell(int32_t(x), int32_t(y));
                }
                throw std::invalid_argument("Native cell selector invalid");
            };
            const auto matches = [](ESM::RefId engine, CellId wire) {
                if (const auto* ext = engine.getIf<ESM::ESM3ExteriorCellRefId>())
                    return wire.asExterior() && wire.asExterior()->gridX() == ext->getX()
                        && wire.asExterior()->gridY() == ext->getY();
                return wire.kind() == CellId::Kind::Interior;
            };

            const auto firstEngineCell = readCell();
            key("doors");
            std::string doorsMode;
            in >> doorsMode;
            if (doorsMode != "auto")
                throw std::invalid_argument("Native runtime doors require automatic discovery");
            key("cell");
            std::string firstCellText;
            in >> firstCellText;
            const auto firstParsed = parseContentCells(firstCellText);
            if (!in || !firstParsed || firstParsed->size() != 1 || !manifest.contains(firstParsed->front())
                || !matches(firstEngineCell, firstParsed->front()))
                throw std::invalid_argument("First native cell mapping invalid");

            key("areas");
            size_t areaCount = 0;
            in >> areaCount;
            if (!in || areaCount < 1 || areaCount > MaxEquipmentCells)
                throw std::invalid_argument("Native area count outside bounds");

            std::vector<std::pair<ESM::RefId, CellId>> cells;
            cells.reserve(areaCount);
            cells.emplace_back(firstEngineCell, firstParsed->front());
            std::ostringstream cellSemantic;
            cellSemantic << firstEngineCell.serializeText() << ':' << firstCellText << '\n';
            for (size_t i = 1; i < areaCount; ++i)
            {
                const auto name = readCell();
                key("cell");
                std::string areaText;
                in >> areaText;
                const auto parsed = parseContentCells(areaText);
                if (!in || !parsed || parsed->size() != 1 || !manifest.contains(parsed->front())
                    || !matches(name, parsed->front()))
                    throw std::invalid_argument("Native area mapping invalid");
                cells.emplace_back(name, parsed->front());
                cellSemantic << name.serializeText() << ':' << areaText << '\n';
            }

            key("actors");
            key("auto");
            std::string navSettingsRaw;
            in >> std::quoted(navSettingsRaw);
            key("respawn");
            uint64_t respawnDelayTicks = 27'000;
            in >> respawnDelayTicks;
            if (!in || navSettingsRaw.empty() || navSettingsRaw.size() > 1024
                || !respawnDelayTicks || respawnDelayTicks > 30ull * 60 * 60 * 24)
                throw std::invalid_argument("Native navigation settings or respawn deadline invalid");
            auto navPath = std::filesystem::u8path(navSettingsRaw);
            if (navPath.is_relative()) navPath = path.parent_path() / navPath;
            const auto navSettings = navPath.string();

            bool levitationEnabled = true, haveLevitation = false;
            bool authoredAi = false, haveAuthoredAi = false;
            bool autoStories = false, haveStories = false;
            bool haveStartingItems = false, haveAcquisitions = false;
            std::vector<Startup::StartingRecord> startingItems;
            ESM::RefId sharedScript;
            std::vector<ESM::RefId> sharedGlobals;
            std::vector<Startup::PersonalRecord> personalScripts;
            std::vector<InventoryServiceBinding::QuestItemSource> acquisitions;

            while (in >> std::ws, in && !in.eof())
            {
                std::string field;
                in >> field;
                if (field == "levitation" && !haveLevitation)
                {
                    int enabled = -1;
                    in >> enabled;
                    if (!in || (enabled != 0 && enabled != 1))
                        throw std::invalid_argument("Native levitation rule invalid");
                    levitationEnabled = enabled != 0;
                    haveLevitation = true;
                }
                else if (field == "authored_ai" && !haveAuthoredAi)
                {
                    int enabled = -1;
                    in >> enabled;
                    if (!in || (enabled != 0 && enabled != 1))
                        throw std::invalid_argument("Native authored_ai policy invalid");
                    authoredAi = enabled != 0;
                    haveAuthoredAi = true;
                }
                else if (field == "stories" && !haveStories)
                {
                    std::string mode;
                    in >> mode;
                    if (!in || (mode != "auto" && mode != "none"))
                        throw std::invalid_argument("Native stories policy invalid (expected auto or none)");
                    autoStories = mode == "auto";
                    haveStories = true;
                }
                else if (field == "starting_items" && !haveStartingItems)
                {
                    size_t count = 0;
                    in >> count;
                    if (!in || count > MaximumStartingItems)
                        throw std::invalid_argument("Native starting item count outside bound");
                    haveStartingItems = true;
                    std::set<ESM::RefId> records;
                    std::set<int> slots;
                    for (size_t i = 0; i < count; ++i)
                    {
                        auto name = record();
                        uint64_t quantity = 0;
                        int slot = -2;
                        in >> quantity >> slot;
                        if (!in || !quantity || quantity > MaximumTransferCount || slot < -1 || slot >= 19
                            || !records.insert(name).second || (slot >= 0 && !slots.insert(slot).second))
                            throw std::invalid_argument("Native starting item quantity, record or slot invalid");
                        startingItems.push_back({name, uint32_t(quantity), slot < 0 ? std::nullopt : std::optional{uint8_t(slot)}});
                    }
                }
                else if (field == "shared_script" && sharedScript.empty())
                {
                    sharedScript = record();
                    key("globals");
                    size_t count = 0;
                    in >> count;
                    if (!in || count > MWScript::WorldScript::MaximumGlobals)
                        throw std::invalid_argument("Shared script global ownership exceeds bound");
                    std::set<ESM::RefId> owned;
                    for (size_t i = 0; i < count; ++i)
                    {
                        auto global = record();
                        if (!owned.insert(global).second)
                            throw std::invalid_argument("Shared script global ownership repeated");
                        sharedGlobals.push_back(global);
                    }
                }
                else if (field == "acquisitions" && !haveAcquisitions)
                {
                    haveAcquisitions = true;
                    size_t count = 0;
                    in >> count;
                    if (!in || !count || count > PersonalScripts::MaximumItemReceiptsPerStory)
                        throw std::invalid_argument("Quest acquisition route budget exceeded");
                    for (size_t i = 0; i < count; ++i)
                    {
                        InventoryServiceBinding::QuestItemSource route;
                        key("story"); in >> route.story;
                        key("container"); in >> route.container;
                        key("item"); route.item = record();
                        key("count"); in >> route.count;
                        if (!in || !route.story || !route.container || route.count <= 0
                            || route.count > PersonalScripts::MaximumItemTransferCount)
                            throw std::invalid_argument("Quest acquisition route invalid");
                        acquisitions.push_back(std::move(route));
                    }
                }
                else if (field == "personal_scripts" && personalScripts.empty())
                {
                    size_t count = 0;
                    in >> count;
                    if (!in || !count || count > PersonalScripts::MaximumStories
                        || count * playerCount > PersonalScripts::MaximumInstances)
                        throw std::invalid_argument("Personal story budget exceeded");
                    std::set<uint64_t> stories;
                    size_t bankScripts = 0;
                    for (size_t i = 0; i < count; ++i)
                    {
                        key("story");
                        uint64_t story = 0;
                        in >> story;
                        if (!in || !story || !stories.insert(story).second)
                            throw std::invalid_argument("Personal story identity invalid or repeated");
                        Startup::PersonalRecord entry;
                        entry.story = story;
                        key("scripts");
                        size_t scripts = 0;
                        in >> scripts;
                        if (!in || !scripts || scripts > PersonalScripts::MaximumScriptsPerBank
                            || (bankScripts += scripts * playerCount) > PersonalScripts::MaximumBankScripts)
                            throw std::invalid_argument("Personal script bank budget exceeded");
                        std::set<ESM::RefId> names;
                        for (size_t j = 0; j < scripts; ++j)
                        {
                            key("script");
                            auto script = record();
                            key("running");
                            int running = -1;
                            in >> running;
                            if (!in || (running != 0 && running != 1) || !names.insert(script).second)
                                throw std::invalid_argument("Personal bank script or running flag invalid");
                            entry.bank.emplace_back(script, running != 0);
                        }
                        entry.script = entry.bank.front().first;
                        key("globals");
                        size_t globals = 0;
                        in >> globals;
                        if (!in || globals > MWScript::WorldScript::MaximumGlobals)
                            throw std::invalid_argument("Personal global budget exceeded");
                        std::set<ESM::RefId> owned;
                        for (size_t j = 0; j < globals; ++j)
                        {
                            auto global = record();
                            if (!owned.insert(global).second)
                                throw std::invalid_argument("Repeated personal global ownership");
                            entry.globals.push_back(global);
                        }
                        key("dialogues");
                        size_t dialogueCount = 0;
                        in >> dialogueCount;
                        if (!in || !dialogueCount || dialogueCount > MWScript::DialogueState::MaximumRecords)
                            throw std::invalid_argument("Personal dialogue record budget exceeded");
                        std::set<ESM::RefId> dialogueOwned;
                        for (size_t j = 0; j < dialogueCount; ++j)
                        {
                            auto id = record();
                            if (!dialogueOwned.insert(id).second)
                                throw std::invalid_argument("Repeated personal dialogue ownership");
                            entry.dialogues.push_back(id);
                        }
                        personalScripts.push_back(std::move(entry));
                    }
                }
                else
                    throw std::invalid_argument("Native optional descriptor field invalid or repeated");
            }

            if (!in || !(in >> std::ws).eof())
                throw std::invalid_argument("Native runtime descriptor trailing or unbound fields invalid");

            InventoryServiceBinding binding;
            binding.mPlayers = std::move(playerIds);
            binding.mActors.reserve(playerCount);
            for (const auto& base : actorBases)
                binding.mActors.push_back({base, {}, 0, false, true, {}, true});
            binding.mPlayerCasts.resize(playerCount);
            binding.mPlayerMelee.resize(playerCount);
            binding.mCharacters.resize(playerCount);
            binding.mCharacterResources.resize(playerCount);
            binding.mLootLevel = lootLevel;
            binding.mLootSeed = uint32_t(lootSeed);
            binding.mStreamExteriors = true;
            binding.mLevitationEnabled = levitationEnabled;
            binding.mAuthoredAi = authoredAi;
            binding.mNpcRespawnDelayTicks = respawnDelayTicks;
            binding.mNeighborLimit = MaximumCampaignActors;
            binding.mActorSelections.emplace();
            binding.mTeleportDoors.emplace();
            binding.mQuestItemSources = std::move(acquisitions);

            std::ostringstream semantic;
            semantic << "native-runtime-1\n" << identity << registration << '\n';
            for (const auto& base : actorBases) semantic << base << '\n';
            semantic << lootLevel << ':' << lootSeed << '\n'
                << "areas:" << areaCount << '\n' << cellSemantic.str()
                << "respawn:" << respawnDelayTicks << "\nlevitation:" << levitationEnabled
                << "\nauthored-ai:" << authoredAi << "\nauto-stories:" << autoStories << '\n';
            for (const auto& item : startingItems)
                semantic << "starting:" << item.record << ':' << item.count << ':'
                    << (item.slot ? int(*item.slot) : -1) << '\n';
            if (!sharedScript.empty())
            {
                semantic << "shared-script:" << sharedScript << '\n';
                for (const auto& global : sharedGlobals) semantic << "shared-global:" << global << '\n';
            }
            for (const auto& entry : personalScripts)
            {
                semantic << "personal-story:" << entry.story << ':' << entry.script << '\n';
                for (const auto& [script, running] : entry.bank)
                    semantic << "personal-member:" << script << ':' << running << '\n';
                for (const auto& global : entry.globals) semantic << "personal-global:" << global << '\n';
                for (const auto& dialogue : entry.dialogues) semantic << "personal-dialogue:" << dialogue << '\n';
            }
            for (const auto& route : binding.mQuestItemSources)
                semantic << "acquisition:" << route.story << ':' << route.container << ':' << route.item << ':' << route.count << '\n';

            return {semantic.str(), std::move(options), std::move(binding), std::move(cells), navSettings,
                std::move(startingItems), sharedScript, std::move(sharedGlobals),
                std::move(personalScripts), autoStories};
        }
    }

    struct InventoryHost::Impl
    {
        Loadout loadout;
        std::vector<std::unique_ptr<PlacementScene>> scenes;
        std::unique_ptr<Environment> environment;
        InventoryService inventory;

        static InventoryServiceBinding bind(Startup& start, Loadout& loadout, CredentialCrypto& crypto,
            std::vector<std::unique_ptr<PlacementScene>>& scenes, std::span<const std::byte> restored)
        {
            std::optional<ActorCampaign> restoredCampaign;
            std::optional<std::vector<ActorSpawnSelection>> savedSpawns;
            if (!restored.empty())
            {
                if (restored.size() > MaximumNativeInventoryImageBytes)
                    throw std::invalid_argument("Native restored image exceeds bound");
                const std::span bytes(reinterpret_cast<const char*>(restored.data()), restored.size());
                restoredCampaign = readActorCampaign(bytes);
                size_t offset = 0;
                if (getAreaWord(restoredCampaign->inventory, offset) != SpawnAreaMagic)
                    throw std::invalid_argument("Native recovery requires canonical area spawn header");
                savedSpawns = readActorSpawns(restoredCampaign->inventory, offset);
            }

            if (!start.sharedScript.empty())
            {
                try
                {
                    start.binding.mSharedScript = admitSharedWorldScript(loadout, start.sharedScript, start.sharedGlobals, crypto);
                }
                catch (const std::invalid_argument&)
                {
                    const ESM::NPC* scriptedNpc = nullptr;
                    for (const auto& candidate : loadout.store().get<ESM::NPC>())
                        if (candidate.mScript == start.sharedScript) { scriptedNpc = &candidate; break; }
                    if (!scriptedNpc) throw;
                    const auto* primary = loadout.store().get<ESM::Script>().search(start.sharedScript);
                    if (!primary) throw;
                    const auto sharedBank = discoverCompanionScripts(loadout.store(), *primary, PersonalScripts::MaximumScriptsPerBank);
                    start.binding.mSharedScript = admitSharedWorldScript(
                        loadout, start.sharedScript, start.sharedGlobals, crypto, sharedBank, scriptedNpc->mId, true);
                }
            }

            if (!start.startingItems.empty())
            {
                MWClass::registerClasses();
                const auto items = MWWorld::inventoryRecords(loadout.store());
                for (const auto& item : start.startingItems)
                {
                    const auto prototype = MWWorld::inventoryRecordId(item.record);
                    if (!items.contains(prototype) || items.at(prototype) != item.record)
                        throw std::invalid_argument("Native starting item missing from winning loadout");
                    MWWorld::ManualRef reference(loadout.store(), item.record);
                    const auto ptr = reference.getPtr();
                    if (!ptr.getClass().getScript(ptr).empty() && !MWWorld::passiveScriptedItem(ptr))
                        throw std::invalid_argument("Native starting item requires unavailable script services");
                    if (item.slot)
                    {
                        const auto slots = ptr.getClass().getEquipmentSlots(ptr).first;
                        if (std::ranges::find(slots, int(*item.slot)) == slots.end())
                            throw std::invalid_argument("Native starting equipment slot incompatible with record");
                    }
                    start.binding.mStartingInventory.push_back({ItemPrototypeId::fromValue(prototype).value(), item.count, item.slot});
                }
            }

            std::vector<ESM::RefId> names;
            std::vector<CellId> wireCells;
            names.reserve(start.cells.size());
            wireCells.reserve(start.cells.size());
            std::set<ESM::RefId> uniqueNames;
            std::set<CellId> uniqueWire;
            for (const auto& [name, wire] : start.cells)
            {
                if (!uniqueNames.insert(name).second || !uniqueWire.insert(wire).second)
                    throw std::invalid_argument("Duplicate native area mapping");
                names.push_back(name);
                wireCells.push_back(wire);
            }

            {
                auto model = std::make_shared<MWWorld::WorldModel>(loadout.store(), loadout.readers(), 1);
                start.binding.mIntervention = [model, names, wireCells](const Transform& player, ESM::RefId effect)
                    -> std::optional<Transform> {
                    const auto origin = std::ranges::find(wireCells, player.cell());
                    if (origin == wireCells.end()) throw std::invalid_argument("Intervention player outside bound cells");
                    const auto& p = player.position();
                    const auto marker = MWWorld::closestInterventionMarker(*model,
                        names[size_t(origin - wireCells.begin())],
                        {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)},
                        ESM::RefId::stringRefId(effect == ESM::MagicEffect::DivineIntervention ? "divinemarker" : "templemarker"), 256);
                    if (marker.isEmpty()) return {};
                    const auto destination = std::ranges::find(names, marker.getCell()->getCell()->getId());
                    if (destination == names.end()) throw std::invalid_argument("Intervention destination outside bound cells");
                    const auto& position = marker.getRefData().getPosition();
                    for (size_t axis = 0; axis < 3; ++axis)
                        if (!std::isfinite(position.pos[axis]) || std::abs(position.pos[axis]) > 1e7f
                            || !std::isfinite(position.rot[axis]))
                            throw std::invalid_argument("Intervention marker transform outside bounds");
                    const auto angle = [](float radians) {
                        double turns = -double(radians) / (2 * std::numbers::pi); turns -= std::floor(turns);
                        return Turn32::fromValue(uint32_t(uint64_t(std::llround(turns * 4294967296.0))));
                    };
                    return Transform(wireCells[size_t(destination - names.begin())],
                        Position3(std::llround(double(position.pos[0]) * 1024), std::llround(double(position.pos[1]) * 1024),
                            std::llround(double(position.pos[2]) * 1024)),
                        Orientation3(angle(position.rot[0]), angle(position.rot[1]), angle(position.rot[2])));
                };
            }

            scenes.resize(names.size());
            start.binding.mAreas.reserve(names.size());
            std::vector<std::vector<ESM::CellRef>> domains(names.size());
            auto fingerprints = std::make_shared<std::vector<std::optional<std::string>>>(names.size());
            auto placementAvailable = std::make_shared<std::vector<bool>>(names.size(), true);
            auto activeAreaFlags = std::make_shared<std::vector<bool>>(names.size(), !start.binding.mStreamExteriors);
            std::vector<size_t> actorCounts(names.size());
            std::vector<BoundContainerPlacement> allBoundContainers;
            std::map<uint64_t, InventoryContainerBinding> allContainerBindings;
            std::vector<BoundActivatorPlacement> allBoundActivators;
            std::map<uint64_t, InventoryContainerBinding> allActivatorBindings;
            const auto isInitialCorpseRecord = [&loadout](const ESM::RefId& base) {
                const auto* npc = loadout.store().get<ESM::NPC>().search(base);
                return npc && npc->mNpdtType != ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS && npc->mNpdt.mHealth <= 0;
            };
            std::ostringstream placement;

            for (size_t cellIndex = 0; cellIndex < names.size(); ++cellIndex)
            {
                const auto& cell = names[cellIndex];
                const auto wireCell = wireCells[cellIndex];
                const auto placedBinding = [wireCell](const Loadout::PlacedInventory& placed) {
                    const auto& p = placed.mRef.mPos.pos;
                    return InventoryContainerBinding{ContainerId::fromValue(placed.mIdentity).value(), wireCell,
                        Position3(std::llround(double(p[0]) * 1024), std::llround(double(p[1]) * 1024),
                            std::llround(double(p[2]) * 1024)), placed.mRef.mRefID, placed.mRef};
                };

                auto references = loadout.placedActors(cell);
                for (const auto& placed : references)
                {
                    if (placed.mScripted || placed.mLeveled || !loadout.store().get<ESM::NPC>().search(placed.mRef.mRefID)
                        || isInitialCorpseRecord(placed.mRef.mRefID))
                        continue;
                    if (start.binding.mCrimeWitnesses.size() >= MaximumCampaignActors)
                        throw std::invalid_argument("Native crime witness capacity exceeded");
                    const auto& p = placed.mRef.mPos.pos;
                    start.binding.mCrimeWitnesses.push_back({placed.mIdentity, wireCell,
                        Position3(std::llround(double(p[0]) * 1024), std::llround(double(p[1]) * 1024),
                            std::llround(double(p[2]) * 1024)), placed.mRef.mRefID, placed.mRef.mPos.rot[2]});
                    placement << "\nwitness:" << placed.mIdentity << ':' << placed.mRef.mRefID
                        << ':' << p[0] << ':' << p[1] << ':' << p[2] << ':' << placed.mRef.mPos.rot[2];
                }

                const auto admittedScriptedNpc = [&](const Loadout::PlacedInventory& ref) {
                    if (!ref.mScripted || ref.mLeveled) return false;
                    const auto* npc = loadout.store().get<ESM::NPC>().search(ref.mRef.mRefID);
                    if (!npc || npc->mScript.empty() || !loadout.store().get<ESM::Script>().search(npc->mScript))
                        return false;
                    return start.binding.mAuthoredAi || start.autoStories || !start.personalScripts.empty()
                        || start.sharedScript == npc->mScript || MWWorld::passiveScriptedNpc(npc->mScript);
                };
                std::vector<NativeActorSpawn> cellActorSpawns;
                for (auto it = references.begin(); it != references.end(); )
                {
                    const auto& ref = *it;
                    if (ref.mLeveled)
                    {
                        if (!start.binding.mAuthoredAi)
                            throw std::invalid_argument("Cell actor requires unsupported script/leveled services: cell="
                                + cell.toDebugString() + " actor=" + ref.mRef.mRefID.toDebugString());
                        start.binding.mActorSelections->push_back({ref.mIdentity, 0});
                        cellActorSpawns.push_back({ref.mIdentity, 0});
                        it = references.erase(it);
                        continue;
                    }
                    if (ref.mScripted && !admittedScriptedNpc(ref))
                    {
                        if (!start.binding.mAuthoredAi)
                            throw std::invalid_argument("Cell actor requires unsupported script/leveled services: cell="
                                + cell.toDebugString() + " actor=" + ref.mRef.mRefID.toDebugString());
                        placement << "\nunavailable-actor:" << ref.mIdentity;
                        Log(Debug::Warning) << "Native actor script unavailable; actor skipped: cell="
                            << cell << " actor=" << ref.mRef.mRefID;
                        it = references.erase(it);
                        continue;
                    }
                    if (start.binding.mAuthoredAi && ref.mScripted
                        && std::ranges::none_of(start.personalScripts, [&](const auto& entry) {
                            const auto script = loadout.store().get<ESM::NPC>().find(ref.mRef.mRefID)->mScript;
                            return entry.script == script || std::ranges::any_of(entry.bank,
                                [&](const auto& member) { return member.first == script; });
                        }) && start.sharedScript.empty())
                        Log(Debug::Warning) << "Native NPC script unavailable; actor simulation retained: cell="
                            << cell << " actor=" << ref.mRef.mRefID;
                    ++it;
                }
                if (references.size() + std::accumulate(actorCounts.begin(), actorCounts.end(), size_t{}) > MaximumCampaignActors)
                    throw std::invalid_argument("Cell actor campaign capacity exceeded");
                actorCounts[cellIndex] = references.size();

                for (const auto& container : loadout.placedContainers(cell))
                {
                    const auto* cont = loadout.store().get<ESM::Container>().search(container.mRef.mRefID);
                    allBoundContainers.push_back({container.mIdentity, container.mRef.mRefID, cell,
                        container.mRef.mIsLocked, !container.mRef.mTrap.empty(), !container.mRef.mKey.empty(), container.mLeveled});
                    allContainerBindings.emplace(container.mIdentity, placedBinding(container));
                    if ((container.mScripted && !(cont && MWWorld::passiveScriptedContainer(cont->mScript)))
                        || !container.mRef.mTrap.empty() || !container.mRef.mKey.empty())
                    {
                        if (!start.binding.mAuthoredAi)
                            throw std::invalid_argument("Object magic requires an ordinary untrapped unkeyed container");
                        placement << "\nunavailable-container:" << container.mIdentity;
                        Log(Debug::Warning) << "Native container inventory unavailable: cell=" << cell
                            << " container=" << container.mRef.mRefID;
                        continue;
                    }
                    if (references.size() + start.binding.mContainers.size() >= MaxEquipmentContainers)
                        throw std::invalid_argument("Inventory owner budget exhausted");
                    references.push_back(container);
                }

                for (const auto& activator : loadout.placedActivators(cell))
                {
                    allBoundActivators.push_back({activator.mIdentity, activator.mRef.mRefID, cell});
                    allActivatorBindings.emplace(activator.mIdentity, placedBinding(activator));
                }

                for (const auto& placed : references)
                {
                    start.binding.mContainers.push_back(placedBinding(placed));
                    const auto& position = start.binding.mContainers.back().mPosition;
                    if (start.binding.mContainers.size() > 1) placement << '\n';
                    placement << std::quoted(cell.serializeText())
                        << ':' << placed.mIdentity << ':' << placed.mRef.mRefID << ':'
                        << position.x() << ':' << position.y() << ':' << position.z();
                }

                auto& world = start.binding.mAreas.emplace_back(InventoryServiceBinding::WorldItems{wireCell, {}});
                world.mActorSpawns = std::move(cellActorSpawns);
                const auto* resolvedCell = loadout.store().get<ESM::Cell>().find(cell);
                if (resolvedCell->isExterior() || resolvedCell->hasWater())
                {
                    if (!std::isfinite(resolvedCell->mWater)) throw std::invalid_argument("Native cell water invalid");
                    world.mWaterLevel = resolvedCell->mWater;
                }
                world.mSunExposed = resolvedCell->isExterior() || (resolvedCell->mData.mFlags & ESM::Cell::QuasiEx);
                world.mSunRegion = resolvedCell->mRegion;
                for (const auto& item : loadout.placedItems(cell, MaximumGroundItemBaselineChunkItems, start.binding.mAuthoredAi))
                {
                    world.mPlacements.emplace_back(item.mIdentity, item.mRef);
                    placement << "\nworld-item:" << item.mIdentity << ':' << item.mRef.mRefID;
                }
                start.binding.mEngineCells.emplace(wireCell, cell);

                for (const auto& [id, ref] : world.mPlacements) domains[cellIndex].push_back(ref);
                if (!start.binding.mStreamExteriors)
                {
                    try
                    {
                        scenes[cellIndex] = std::make_unique<PlacementScene>(loadout, cell, domains[cellIndex]);
                        (*fingerprints)[cellIndex] = scenes[cellIndex]->fingerprint();
                    }
                    catch (const PlacementSceneUnavailable& error)
                    {
                        if (!start.binding.mAuthoredAi) throw;
                        (*placementAvailable)[cellIndex] = false;
                        (*fingerprints)[cellIndex] = std::string("placement-unavailable-1:") + error.what() + '\n';
                        Log(Debug::Warning) << "Native item placement unavailable: " << error.what();
                    }
                    placement << *(*fingerprints)[cellIndex];
                    scenes[cellIndex].reset();
                }
                world.mPlacement = [&loadout, &scenes, cellIndex, placementAvailable, activeAreaFlags,
                    cell, domain = domains[cellIndex], fingerprints, authoredAi = start.binding.mAuthoredAi](
                    const auto& actor, const auto& item, const auto& view, auto worldState) {
                    if (!(*placementAvailable)[cellIndex])
                        throw PlacementSceneUnavailable("Native item placement requires unavailable cell script services");
                    if (!(*activeAreaFlags)[cellIndex])
                        throw std::invalid_argument("Native cell is not active");
                    if (!scenes[cellIndex])
                    {
                        try
                        {
                            auto built = std::make_unique<PlacementScene>(loadout, cell, domain);
                            if (!(*fingerprints)[cellIndex]) (*fingerprints)[cellIndex] = built->fingerprint();
                            else if (built->fingerprint() != *(*fingerprints)[cellIndex])
                                throw std::invalid_argument("Native cell resources changed after binding");
                            scenes[cellIndex] = std::move(built);
                        }
                        catch (const PlacementSceneUnavailable& error)
                        {
                            if (!authoredAi) throw;
                            (*placementAvailable)[cellIndex] = false;
                            Log(Debug::Warning) << "Native item placement unavailable: " << error.what();
                            throw;
                        }
                    }
                    return scenes[cellIndex]->resolve(actor, item, view, worldState);
                };

                const bool allowAdmittedLua = !loadout.store().getLuaScriptsCfg().mScripts.empty();
                for (const auto& door : loadout.ordinaryDoors(cell, 128, allowAdmittedLua))
                {
                    if (start.binding.mDoors.size() == 16384)
                        throw std::invalid_argument("Native ordinary door campaign budget exceeded");
                    start.binding.mDoors.push_back({door.mIdentity, wireCell, door.mRef});
                    placement << "\nordinary:" << cellIndex << ":" << door.mIdentity << ":" << door.mRef.mRefID;
                }
                placement << "\narea:" << cellIndex << ':' << std::quoted(cell.serializeText());

                const auto angle = [](float radians) {
                    double turns = -double(radians) / (2 * std::numbers::pi);
                    turns -= std::floor(turns);
                    return Turn32::fromValue(uint32_t(uint64_t(std::llround(turns * 4294967296.0))));
                };
                for (const auto& door : loadout.teleportDoors(cell, names, allowAdmittedLua))
                {
                    auto& doors = *start.binding.mTeleportDoors;
                    if (doors.size() == std::min<size_t>(65536, 32 * names.size()))
                        throw std::invalid_argument("Native teleport campaign budget exceeded");
                    const auto& dest = door.mRef.mDoorDest;
                    const Position3 position(std::llround(double(door.mRef.mPos.pos[0]) * 1024),
                        std::llround(double(door.mRef.mPos.pos[1]) * 1024), std::llround(double(door.mRef.mPos.pos[2]) * 1024));
                    doors.push_back({door.mIdentity, wireCell, position,
                        Transform(wireCells.at(size_t(std::ranges::find(names, door.mDestination) - names.begin())),
                            Position3(std::llround(double(dest.pos[0]) * 1024), std::llround(double(dest.pos[1]) * 1024),
                                std::llround(double(dest.pos[2]) * 1024)),
                            Orientation3(angle(dest.rot[0]), angle(dest.rot[1]), angle(dest.rot[2])))});
                    placement << "\nteleport:" << cellIndex << ':' << door.mIdentity << ':' << door.mRef.mRefID;
                }
            }

            {
                std::map<std::tuple<uint32_t, int32_t, int32_t>, size_t> exteriorActorCounts;
                for (size_t i = 0; i < wireCells.size(); ++i)
                    if (const auto* ext = wireCells[i].asExterior())
                        exteriorActorCounts.emplace(std::tuple{ext->worldspace().value(), ext->gridX(), ext->gridY()}, actorCounts[i]);
                for (size_t i = 0; i < wireCells.size(); ++i)
                {
                    size_t visibleActors = 0;
                    if (const auto* ext = wireCells[i].asExterior())
                    {
                        for (int dy = -1; dy <= 1; ++dy)
                            for (int dx = -1; dx <= 1; ++dx)
                                if (const auto found = exteriorActorCounts.find(
                                        std::tuple{ext->worldspace().value(), ext->gridX() + dx, ext->gridY() + dy});
                                    found != exteriorActorCounts.end())
                                    visibleActors += found->second;
                    }
                    else visibleActors = actorCounts[i];
                    if (visibleActors > MaximumEquipmentSnapshotActors)
                        throw std::invalid_argument("Native player neighborhood exceeds actor appearance budget");
                }
            }
            size_t itemCount = 0;
            for (const auto& domain : domains) itemCount += domain.size();
            if (itemCount > PlainEquipmentValues::MaxWorldItems)
                throw std::invalid_argument("Native area world placement budget exceeded");
            start.binding.mAreaActivity = [&scenes, activeAreaFlags](const auto& active) {
                *activeAreaFlags = active;
                for (size_t i = 0; i < scenes.size(); ++i)
                    if (!active[i]) scenes[i].reset();
            };
            for (auto& scene : scenes) scene.reset();

            {
                auto& selections = *start.binding.mActorSelections;
                std::ranges::sort(selections, {}, &ActorSpawnSelection::mPlacement);
                validateActorSpawns(selections);
                if (savedSpawns && *savedSpawns != selections)
                    throw std::invalid_argument("Saved actor spawn domain differs from content placements");
                for (const auto& spawn : selections)
                    placement << "\nspawn:" << spawn.mPlacement << ':' << spawn.mRecord;
            }

            // Bind cell actors, collision/navigation scenes, melee/cast/hit animations.
            std::function<void(std::span<const std::span<const char>>)> updateStartupDemand;
            {
                const auto isActor = [&](const InventoryContainerBinding& owner) {
                    return (loadout.store().get<ESM::NPC>().search(owner.mBase) && !isInitialCorpseRecord(owner.mBase))
                        || loadout.store().get<ESM::Creature>().search(owner.mBase);
                };
                const auto primaryIt = std::ranges::find_if(start.binding.mContainers, isActor);
                if (primaryIt == start.binding.mContainers.end())
                    throw std::invalid_argument("Native runtime requires at least one bound actor");
                const auto& owner = *primaryIt;
                std::array<float, 3> homeDestination{};
                std::copy(std::begin(owner.mPlacement->mPos.pos), std::end(owner.mPlacement->mPos.pos), homeDestination.begin());

                std::ranges::sort(start.binding.mDoors, {}, &InventoryServiceBinding::OrdinaryDoorPlacement::mId);
                std::vector<uint64_t> doors;
                doors.reserve(start.binding.mDoors.size());
                for (const auto& door : start.binding.mDoors) doors.push_back(door.mId);
                std::ranges::sort(doors);

                std::vector<InventoryContainerBinding> neighborOwners;
                for (const auto& value : start.binding.mContainers)
                    if (value.mId != owner.mId && isActor(value)) neighborOwners.push_back(value);
                std::ranges::sort(neighborOwners, {}, [](const auto& value) { return value.mId.value(); });

                const auto regions = actorProcessingRegions(names);
                std::map<ESM::RefId, size_t> cellToRegion;
                for (size_t r = 0; r < regions.size(); ++r)
                    for (auto cell : regions[r]) cellToRegion.emplace(cell, r);
                std::map<CellId, ESM::RefId> wireToEngine;
                for (size_t i = 0; i < names.size(); ++i) wireToEngine.emplace(wireCells[i], names[i]);
                std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>> processing;
                std::map<uint64_t, ESM::RefId> actorCells;
                const auto addProcessing = [&](const InventoryContainerBinding& actor) {
                    const auto cell = wireToEngine.at(actor.mCell);
                    actorCells.emplace(actor.mId.value(), cell);
                    processing.emplace_back(actor.mId.value(), regions.at(cellToRegion.at(cell)));
                };
                const size_t playerCount = start.binding.mPlayers.size();
                addProcessing(owner);
                for (const auto& adjacent : neighborOwners) addProcessing(adjacent);
                start.binding.mBoundHits.emplace(processing.size() + playerCount);

                const auto createScene = [&loadout, authoredAi = start.binding.mAuthoredAi,
                    processing, names, cellToRegion, regions, navSettings = start.navSettings, homeDestination, doors](
                    std::span<const DynamicActorBody> dynamic = {}, const ActorGeometryDemand& demand = {}) {
                    auto domains = processing;
                    ActorGeometryDemand effective = demand;
                    for (const auto& body : dynamic)
                    {
                        auto cells = std::vector{body.cell};
                        if (body.cell.is<ESM::ESM3ExteriorCellRefId>())
                            if (const auto found = cellToRegion.find(body.cell); found != cellToRegion.end())
                                cells = regions[found->second];
                        domains.emplace_back(body.actor, std::move(cells));
                        effective.actorCells.emplace(body.actor, body.cell);
                    }
                    auto scene = std::make_shared<InteriorActorScene>(loadout, domains,
                        "meshes/base_anim.nif", "meshes/base_animkna.nif", dynamic, names, effective);
                    scene->bindDoors(doors, true);
                    scene->enableMovementEffects();
                    scene->enableNavigation(navSettings);
                    if (authoredAi) scene->enableAuthoredAi();
                    else scene->travelTo(homeDestination, false);
                    return scene;
                };

                ActorGeometryDemand startupDemand;
                if (start.binding.mStreamExteriors)
                {
                    std::vector<ESM::RefId> initialActive;
                    if (!start.binding.mAuthoredAi)
                    {
                        const auto ownerWire = owner.mCell;
                        for (size_t i = 0; i < names.size(); ++i)
                            if (sharesCellNeighborhood(ownerWire, wireCells[i]))
                                initialActive.push_back(names[i]);
                    }
                    if (restoredCampaign && !restoredCampaign->actor.empty())
                        startupDemand = InteriorActorScene::savedWitnessDemand(
                            restoredCampaign->actor, initialActive, names, actorCells);
                    else
                    {
                        startupDemand.filtered = true;
                        startupDemand.activeCells = std::move(initialActive);
                        startupDemand.actorCells = actorCells;
                    }
                }
                auto scene = createScene({}, startupDemand);
                auto liveDemand = std::make_shared<ActorGeometryDemand>(startupDemand);
                if (start.binding.mStreamExteriors && restoredCampaign && !restoredCampaign->actor.empty())
                {
                    std::vector<ESM::RefId> baseActive = startupDemand.activeCells;
                    updateStartupDemand = [liveDemand, baseActive = std::move(baseActive), names, actorCells,
                        savedActor = restoredCampaign->actor](std::span<const std::span<const char>> extraImages) {
                        *liveDemand = InteriorActorScene::savedWitnessDemand(
                            savedActor, baseActive, names, actorCells, extraImages);
                    };
                }
                auto hasStreamedOnce = std::make_shared<bool>(false);
                start.binding.mCreateActorSet = [createScene, sceneWeak = std::weak_ptr<InteriorActorScene>(scene),
                    actorCells, liveDemand, hasStreamedOnce, streamExteriors = start.binding.mStreamExteriors](
                    std::span<const DynamicActorBody> dynamic) {
                    if (!streamExteriors) return createScene(dynamic);
                    if (*hasStreamedOnce)
                        if (auto live = sceneWeak.lock(); live && live->loaded())
                            return createScene(dynamic, live->currentDemand(actorCells));
                    return createScene(dynamic, *liveDemand);
                };
                start.binding.mBindPhysicsPlayers = [&loadout](InteriorActorScene& target,
                    std::span<const DynamicActorBody> bodies) { target.bindPlayers(loadout, bodies); };
                start.binding.mPrepareStagedPlayers = [&loadout](InteriorActorScene& target,
                    std::span<const DynamicActorBody> bodies, std::span<const ActorSceneDoor> activeDoors,
                    std::span<const std::span<const char>> images, std::span<const uint64_t> removed) {
                    return target.prepareStagedPlayers(loadout, bodies, activeDoors, images, removed);
                };
                for (const auto& area : start.binding.mAreas)
                    start.binding.mCollisionCells.push_back(area.mCell);
                if (!start.binding.mAuthoredAi) start.binding.mTravelDestination = homeDestination;

                start.binding.mEnchantedWeaponsAreMagical = scene->enchantedWeaponsAreMagical();
                start.binding.mOnlyAppropriateAmmunitionBypassesResistance = scene->onlyAppropriateAmmunitionBypassesResistance();
                start.binding.mUncappedDamageFatigue = scene->uncappedDamageFatigue();
                start.binding.mClassicReflectedAbsorb = scene->classicReflectedAbsorb();

                auto boundMelee = scene->bindMeleeAnimation("handtohand", "chop", 1.f);
                placement << boundMelee.mResourceIdentity;
                start.binding.mBoundMelee = std::move(boundMelee);

                start.binding.mBoundCasts = scene->bindCastAnimations();
                placement << start.binding.mBoundCasts->resourceIdentity;
                for (size_t i = 0; i < playerCount; ++i)
                {
                    start.binding.mPlayerCasts[i] = scene->bindCastAnimations(start.binding.mActors[i].mBase);
                    placement << "\ncast-participant:" << i << ':' << start.binding.mPlayerCasts[i].resourceIdentity;
                }
                {
                    auto& hits = *start.binding.mBoundHits;
                    std::vector<ESM::RefId> participants;
                    participants.reserve(playerCount + 1 + neighborOwners.size());
                    for (const auto& playerActor : start.binding.mActors) participants.push_back(playerActor.mBase);
                    participants.push_back(owner.mBase);
                    for (const auto& adjacent : neighborOwners) participants.push_back(adjacent.mBase);
                    if (hits.size() != participants.size())
                        throw std::invalid_argument("Native hit resource placement domain invalid");
                    for (size_t i = 0; i < participants.size(); ++i)
                    {
                        hits[i] = scene->bindHitAnimations(participants[i], true);
                        placement << "\nhit-participant:" << i << ':' << hits[i].resourceIdentity;
                    }
                }

                start.binding.mWeaponMelee = [scene, actor = owner.mBase,
                    cache = std::map<std::pair<ESM::RefId, std::string>, MeleeAnimation>{}]
                    (const ESM::Weapon* weapon, std::string_view direction) mutable {
                    const std::string mode(direction.empty() ? std::string_view("chop") : direction);
                    const auto key = std::pair{weapon ? weapon->mId : ESM::RefId{}, mode};
                    if (const auto found = cache.find(key); found != cache.end()) return found->second;
                    if (cache.size() >= 3 * (PlainEquipmentValues::MaxItems + 1))
                        throw std::invalid_argument("Native weapon animation cache exceeded inventory bound");
                    return cache.emplace(key, scene->bindWeaponMeleeAnimation(actor, weapon, mode)).first->second;
                };

                for (const auto& adjacent : neighborOwners)
                {
                    const auto casts = scene->bindCastAnimations(adjacent.mBase);
                    start.binding.mDynamicCasts.emplace(adjacent.mId.value(), casts);
                    placement << "\ncell-caster:" << adjacent.mId.value() << ':' << casts.resourceIdentity;
                    auto bound = [scene, actor = adjacent.mBase,
                        cache = std::map<std::pair<ESM::RefId, std::string>, MeleeAnimation>{}]
                        (const ESM::Weapon* weapon, std::string_view direction) mutable {
                        const std::string mode(direction.empty() ? std::string_view("chop") : direction);
                        const auto key = std::pair{weapon ? weapon->mId : ESM::RefId{}, mode};
                        if (const auto found = cache.find(key); found != cache.end()) return found->second;
                        if (cache.size() >= 3 * (PlainEquipmentValues::MaxItems + 1))
                            throw std::invalid_argument("Native neighbor animation cache exceeded bound");
                        return cache.emplace(key, scene->bindWeaponMeleeAnimation(actor, weapon, mode)).first->second;
                    };
                    placement << "\nneighbor-melee:" << adjacent.mId.value() << ':' << bound(nullptr, "chop").identity();
                    start.binding.mNeighborMeleeSet.push_back(std::move(bound));
                }

                for (size_t i = 0; i < start.binding.mPlayerMelee.size(); ++i)
                {
                    start.binding.mPlayerMelee[i] = [scene, actor = start.binding.mActors[i].mBase,
                        cache = std::map<std::pair<ESM::RefId, std::string>, MeleeAnimation>{}]
                        (const ESM::Weapon* weapon, std::string_view direction) mutable {
                        const bool ranged = weapon && (weapon->mData.mType == ESM::Weapon::MarksmanBow
                            || weapon->mData.mType == ESM::Weapon::MarksmanCrossbow
                            || weapon->mData.mType == ESM::Weapon::MarksmanThrown);
                        const auto key = std::pair{weapon ? weapon->mId : ESM::RefId{},
                            ranged ? std::string("shoot") : std::string(direction)};
                        if (const auto found = cache.find(key); found != cache.end()) return found->second;
                        if (cache.size() >= 3 * (PlainEquipmentValues::MaxItems + 1))
                            throw std::invalid_argument("Native player animation cache exceeded bound");
                        return cache.emplace(key, scene->bindWeaponMeleeAnimation(actor, weapon, key.second)).first->second;
                    };
                }

                const auto meleeIdentity = start.binding.mBoundMelee->mResourceIdentity;
                start.binding.mNavigationActivity = [scene, createScene, meleeIdentity, &loadout,
                    hits = *start.binding.mBoundHits,
                    participants = [&] {
                        std::vector<ESM::RefId> actors;
                        actors.reserve(start.binding.mActors.size() + 1 + neighborOwners.size());
                        for (const auto& playerActor : start.binding.mActors) actors.push_back(playerActor.mBase);
                        actors.push_back(owner.mBase);
                        for (const auto& adjacent : neighborOwners) actors.push_back(adjacent.mBase);
                        return actors;
                    }()](bool active, const DynamicActorSet& actors, const ActorSceneWorld& world) {
                    if (active && !scene->loaded())
                    {
                        std::vector<DynamicActorBody> bodies;
                        for (const auto& body : actors.bodies) bodies.push_back(body.collision);
                        auto fresh = createScene(bodies);
                        if (!bodies.empty() && DynamicActorSet::resources(*fresh) != actors.collisionResources)
                            throw std::invalid_argument("Summon collision resources changed after unloading");
                        if (fresh->bindMeleeAnimation("handtohand", "chop", 1.f).mResourceIdentity != meleeIdentity)
                            throw std::invalid_argument("Native melee resource changed after binding");
                        for (size_t i = 0; i < participants.size(); ++i)
                        {
                            const auto rebound = fresh->bindHitAnimations(participants[i], true);
                            if (rebound.resourceIdentity != hits[i].resourceIdentity
                                || rebound.animations != hits[i].animations
                                || rebound.knockout != hits[i].knockout || rebound.knockdown != hits[i].knockdown
                                || rebound.deaths != hits[i].deaths)
                                throw std::invalid_argument("Native hit resource changed after binding");
                        }
                        for (const auto& body : actors.bodies)
                        {
                            const auto rebound = fresh->bindHitAnimations(body.collision.record, true);
                            std::istringstream animation(rebound.resourceIdentity);
                            if (Files::getHash("native-summon-animation", animation) != body.animationResources)
                                throw std::invalid_argument("Summon animation resources changed after unloading");
                            const auto casts = fresh->bindCastAnimations(body.collision.record);
                            if (body.casting)
                            {
                                const auto& cast = *body.casting;
                                const auto timing = casts.ranges.at(cast.range);
                                if (cast.elapsed >= timing.stopTicks || (cast.phase >= ActorCampaignCast::Released
                                        ? cast.elapsed < timing.releaseTicks : cast.elapsed >= timing.releaseTicks))
                                    throw std::invalid_argument("Summon cast clock changed after unloading");
                            }
                        }
                        fresh->replaceWorld(world);
                        scene->copyPlayersTo(loadout, *fresh);
                        scene->reload(*fresh);
                    }
                    else if (!active) scene->unload();
                };

                start.binding.mGeometryActivity = [scene, createScene, names, actorCells, liveDemand, hasStreamedOnce, &loadout,
                    processing, cellToRegion, regions, doors, navSettings = start.navSettings,
                    authoredAi = start.binding.mAuthoredAi, homeDestination,
                    retained = std::vector<bool>{}](const std::vector<bool>& active,
                    const DynamicActorSet& actors, const ActorSceneWorld& world,
                    std::span<const ActorSceneDoor> activeDoors,
                    std::span<const std::span<const char>> extraImages) mutable {
                    std::vector<ESM::RefId> demanded;
                    for (size_t i = 0; i < active.size(); ++i) if (active[i]) demanded.push_back(names.at(i));
                    if (active == retained && (!scene->loaded() || scene->geometryMatches(demanded))) return;
                    if (demanded.empty())
                        scene->unload();
                    else
                    {
                        if (demanded.size() > MaxActiveProcessingCells)
                            throw std::invalid_argument("Active cell residency demand exceeds processing budget");
                        std::vector<DynamicActorBody> bodies;
                        for (const auto& body : actors.bodies) bodies.push_back(body.collision);
                        auto demand = scene->demandFor(demanded, actorCells, names, extraImages);
                        auto domains = processing;
                        ActorGeometryDemand effective = demand;
                        for (const auto& body : bodies)
                        {
                            auto cells = std::vector{body.cell};
                            if (body.cell.is<ESM::ESM3ExteriorCellRefId>())
                                if (const auto found = cellToRegion.find(body.cell); found != cellToRegion.end())
                                    cells = regions[found->second];
                            domains.emplace_back(body.actor, std::move(cells));
                            effective.actorCells.emplace(body.actor, body.cell);
                        }
                        if (!scene->applyGeometryDemand(loadout, domains, "meshes/base_anim.nif", "meshes/base_animkna.nif",
                                bodies, names, effective, doors, navSettings, authoredAi, homeDestination, world, activeDoors))
                        {
                            auto fresh = createScene(bodies, demand);
                            if (fresh->fingerprint() != scene->fingerprint()
                                || (!bodies.empty() && DynamicActorSet::resources(*fresh) != actors.collisionResources))
                                throw std::invalid_argument("Streamed collision resources changed after binding");
                            fresh->replaceWorld(world);
                            scene->copyPlayersTo(loadout, *fresh);
                            auto restoredStep = fresh->prepareRestore(scene->image(), activeDoors);
                            fresh->install(*restoredStep);
                            scene->installActorSet(*fresh);
                        }
                        *liveDemand = std::move(demand);
                        *hasStreamedOnce = true;
                    }
                    retained = active;
                };

                placement << scene->fingerprint();
                start.binding.mNavigatingActor = std::move(scene);
            }

            AdmittedContentStories discoveredStories;
            if (start.autoStories)
            {
                std::vector<BoundNpcPlacement> boundNpcs;
                std::vector<uint64_t> reservedStories;
                for (const auto& entry : start.personalScripts) reservedStories.push_back(entry.story);
                for (const auto& container : start.binding.mContainers)
                    if (loadout.store().get<ESM::NPC>().search(container.mBase))
                        boundNpcs.push_back({container.mId.value(), container.mBase,
                            start.binding.mEngineCells.at(container.mCell), isInitialCorpseRecord(container.mBase)});
                discoveredStories = discoverAdmittedStories(
                    loadout.store(), loadout.contentFingerprint(), boundNpcs, allBoundContainers,
                    start.sharedScript, crypto,
                    [&loadout](ESM::RefId cell, uint64_t refId) {
                        try { loadout.validateDisableEncounter(cell, refId); return true; }
                        catch (const std::exception&) { return false; }
                    },
                    AdmittedContentStories::AutoStoryIdBase, reservedStories, allBoundActivators);

                const auto bindScriptedActivation = [&](uint64_t placementId) {
                    const bool alreadyBound = std::ranges::any_of(start.binding.mScriptedActivations,
                        [&](const auto& existing) { return existing.mId.value() == placementId; });
                    if (alreadyBound) return;
                    if (const auto it = allContainerBindings.find(placementId); it != allContainerBindings.end())
                    {
                        start.binding.mScriptedActivations.push_back(it->second);
                        return;
                    }
                    const auto contIt = std::ranges::find(start.binding.mContainers, placementId,
                        [](const auto& existing) { return existing.mId.value(); });
                    if (contIt != start.binding.mContainers.end())
                        start.binding.mScriptedActivations.push_back(*contIt);
                    else
                        throw std::invalid_argument("Auto-admitted scripted activation placement absent");
                };
                for (const auto& story : discoveredStories.stories)
                {
                    placement << "\nauto-story:" << story.story << ':' << story.placement << ':' << story.sourceBase
                              << ':' << (story.containerActivation ? 1 : 0)
                              << ':' << (story.activatorSource ? 1 : 0);
                    if (story.activatorSource)
                    {
                        const bool alreadyBound = std::ranges::any_of(start.binding.mScriptedActivators,
                            [&](const auto& existing) { return existing.mId.value() == story.placement; });
                        if (!alreadyBound)
                            start.binding.mScriptedActivators.push_back(allActivatorBindings.at(story.placement));
                    }
                    if (story.containerActivation)
                        bindScriptedActivation(story.placement);
                    for (const auto& act : story.activations)
                        bindScriptedActivation(act.reference);
                }
                for (const auto& route : discoveredStories.acquisitions)
                {
                    const bool alreadyBound = std::ranges::any_of(start.binding.mQuestItemSources,
                        [&](const auto& existing) { return existing.container == route.container && existing.item == route.item; });
                    if (!alreadyBound)
                    {
                        start.binding.mQuestItemSources.push_back({route.story, route.container, route.item, route.count});
                        placement << "\nauto-acquisition:" << route.story << ':' << route.container
                                  << ':' << route.item << ':' << route.count;
                    }
                }
                Log(Debug::Info) << "Content-driven story admission: admitted=" << discoveredStories.stories.size()
                                 << " acquisitions=" << discoveredStories.acquisitions.size()
                                 << " scripted-containers=" << discoveredStories.scriptedContainerPlacements.size()
                                 << " scanned=" << discoveredStories.scannedScripts
                                 << " skipped=" << discoveredStories.rejectedScripts;
            }

            if (!loadout.store().getLuaScriptsCfg().mScripts.empty())
            {
                std::vector<LuaBoundObject> luaObjects;
                for (const auto& container : start.binding.mContainers)
                {
                    if (!container.mPlacement) continue;
                    const uint32_t recType = loadout.store().get<ESM::NPC>().search(container.mBase) ? ESM::REC_NPC_
                        : loadout.store().get<ESM::Container>().search(container.mBase) ? ESM::REC_CONT : 0;
                    if (!recType) continue;
                    luaObjects.push_back({container.mId.value(), container.mPlacement->mRefNum, container.mBase, recType});
                }
                CredentialDigest luaSeed;
                const auto seedInput = start.text + '\n' + loadout.contentFingerprint();
                if (!crypto.sha256(std::as_bytes(std::span(seedInput)), luaSeed))
                    throw std::runtime_error("Server Lua campaign digest unavailable");
                uint64_t luaCampaignId = 0;
                for (size_t i = 0; i < 8; ++i)
                    luaCampaignId |= uint64_t(std::to_integer<unsigned char>(luaSeed.bytes[i])) << (8 * i);
                if (!luaCampaignId) luaCampaignId = 1;
                start.binding.mLuaRuntime = NativeLuaRuntime::admit(
                    loadout.store(), loadout.options().mDataPaths, loadout.options().mArchives,
                    loadout.encoder(), loadout.contentFingerprint(), luaCampaignId, luaObjects, crypto);
                if (start.binding.mLuaRuntime)
                {
                    placement << "\nserver-lua:";
                    static constexpr char hex[] = "0123456789abcdef";
                    for (auto b : start.binding.mLuaRuntime->identity().bytes)
                    {
                        const unsigned v = std::to_integer<unsigned>(b);
                        placement << hex[v >> 4] << hex[v & 0xfu];
                    }
                }
            }

            auto material = start.text + placement.str() + '\n' + loadout.contentFingerprint();
            CredentialDigest digest;
            if (!crypto.sha256(std::as_bytes(std::span(material)), digest))
                throw std::runtime_error("Native content binding digest unavailable");
            for (size_t i = 0; i < digest.bytes.size(); ++i)
                start.binding.mContent[i] = std::to_integer<unsigned char>(digest.bytes[i]);

            std::vector<PersonalScripts::Definition> definitions;
            if (!discoveredStories.stories.empty())
            {
                for (const auto& story : discoveredStories.stories)
                {
                    PersonalScripts::Definition definition{0, story.story, story.primary};
                    definition.members = story.members;
                    definition.running = true;
                    definition.dialogues = story.dialogues;
                    definition.encounter = PersonalScripts::EncounterBinding{story.placement, story.sourceBase, story.sourceCell};
                    definition.containerActivation = story.containerActivation;
                    definition.activatorSource = story.activatorSource;
                    definition.activations = story.activations;
                    definition.initialTopics = story.initialTopics;
                    for (auto player : start.binding.mPlayers)
                    {
                        definition.character = player.value();
                        definitions.push_back(definition);
                    }
                }
            }
            if (!start.personalScripts.empty())
            {
                std::vector<const InventoryContainerBinding*> npcContainers;
                for (const auto& container : start.binding.mContainers)
                    if (loadout.store().get<ESM::NPC>().search(container.mBase))
                        npcContainers.push_back(&container);
                for (size_t storyIdx = 0; storyIdx < start.personalScripts.size(); ++storyIdx)
                {
                    const auto& entry = start.personalScripts[storyIdx];
                    std::vector<ESM::Dialogue> dialogues;
                    for (const auto& id : entry.dialogues)
                    {
                        const auto* dialogue = loadout.store().get<ESM::Dialogue>().search(id);
                        if (!dialogue) throw std::invalid_argument("Personal dialogue absent from winning content");
                        dialogues.push_back(*dialogue);
                    }

                    const InventoryContainerBinding* targetOwner = nullptr;
                    for (const auto* candidate : npcContainers)
                    {
                        const auto* npc = loadout.store().get<ESM::NPC>().search(candidate->mBase);
                        if (npc && !npc->mScript.empty()
                            && (entry.script == npc->mScript
                                || std::ranges::any_of(entry.bank, [&](const auto& member) { return member.first == npc->mScript; })))
                        {
                            if (start.binding.mAuthoredAi && targetOwner)
                                throw std::invalid_argument("Town story script has multiple bound placements");
                            targetOwner = candidate;
                            if (!start.binding.mAuthoredAi) break;
                        }
                    }
                    if (start.binding.mAuthoredAi && !targetOwner)
                        throw std::invalid_argument("Town story requires one bound NPC with the admitted bank script");
                    if (!targetOwner)
                        for (const auto* candidate : npcContainers)
                            if (std::ranges::any_of(dialogues, [&](const auto& d) {
                                    return d.mType == ESM::Dialogue::Topic
                                        && std::ranges::any_of(d.mInfo, [&](const auto& info) { return info.mActor == candidate->mBase; });
                                }))
                            {
                                targetOwner = candidate;
                                break;
                            }
                    if (!targetOwner && !npcContainers.empty())
                        targetOwner = npcContainers[storyIdx < npcContainers.size() ? storyIdx : 0];

                    auto bank = entry.bank;
                    const auto* targetNpc = targetOwner ? loadout.store().get<ESM::NPC>().search(targetOwner->mBase) : nullptr;
                    if (targetNpc && !targetNpc->mScript.empty()
                        && std::ranges::none_of(bank, [&](const auto& member) { return member.first == targetNpc->mScript; }))
                        bank.emplace_back(targetNpc->mScript, true);

                    std::vector<ESM::Script> records;
                    for (const auto& [id, running] : bank)
                    {
                        const auto* record = loadout.store().get<ESM::Script>().search(id);
                        if (!record) throw std::invalid_argument("Personal bank script absent from winning content");
                        records.push_back(*record);
                    }
                    const auto source = targetOwner ? targetOwner->mBase : start.binding.mContainers.at(0).mBase;
                    auto script = admitSharedWorldScript(loadout, entry.script, entry.globals, crypto, records, source, true);
                    PersonalScripts::Definition definition{0, entry.story, std::move(script)};
                    definition.dialogues = std::move(dialogues);
                    definition.running = bank.front().second;
                    for (size_t i = 1; i < bank.size(); ++i)
                        definition.members.push_back({admitSharedWorldScript(loadout, bank[i].first,
                            entry.globals, crypto, records, source, true), bank[i].second});

                    if (!targetOwner)
                        throw std::invalid_argument("Story encounter requires one bound NPC placement");
                    const auto& owner = *targetOwner;
                    const auto* npc = loadout.store().get<ESM::NPC>().search(owner.mBase);
                    const bool inScene = owner.mId.value() == start.binding.mNavigatingActor->snapshot().mActor
                        || std::ranges::any_of(start.binding.mNavigatingActor->neighborSnapshots(),
                            [&](const auto& snapshot) { return snapshot.mActor == owner.mId.value(); });
                    if (!npc || !inScene)
                        throw std::invalid_argument("Story encounter source must be a living bound NPC placement");
                    const auto ownerCell = start.binding.mEngineCells.at(owner.mCell);
                    definition.encounter = PersonalScripts::EncounterBinding{owner.mId.value(), owner.mBase, ownerCell};
                    loadout.validateDisableEncounter(ownerCell, owner.mId.value());

                    for (auto player : start.binding.mPlayers)
                    { definition.character = player.value(); definitions.push_back(definition); }
                }
            }

            if (start.binding.mAuthoredAi)
            {
                ESM::Script bank;
                bank.blank();
                bank.mId = ESM::RefId::stringRefId("tes3mp_town_dialogue");
                if (loadout.store().get<ESM::Script>().search(bank.mId))
                    throw std::invalid_argument("Town dialogue bank conflicts with content");
                bank.mScriptText = "begin tes3mp_town_dialogue\nend\n";
                const std::array bankRecords{bank};
                auto script = std::make_shared<const SharedWorldScript>(bank, std::vector<ESM::Global>{},
                    loadout.contentFingerprint(), crypto, bankRecords);
                PersonalScripts::Definition definition{0, StockDialogueStory, std::move(script)};
                definition.running = false;
                definition.stockDialogue = true;
                std::vector<std::unique_ptr<MWWorld::ManualRef>> speakers;
                for (const auto& owner : start.binding.mContainers)
                    if (loadout.store().get<ESM::NPC>().search(owner.mBase))
                        speakers.push_back(std::make_unique<MWWorld::ManualRef>(loadout.store(), owner.mBase));
                size_t infos = 0, bytes = 0;
                std::set<ESM::RefId> referencedJournals;
                for (const auto& record : loadout.store().get<ESM::Dialogue>())
                {
                    if (record.mType != ESM::Dialogue::Topic && record.mType != ESM::Dialogue::Greeting) continue;
                    ESM::Dialogue admitted;
                    admitted.blank();
                    admitted.mId = record.mId; admitted.mStringId = record.mStringId; admitted.mType = record.mType;
                    for (const auto& info : record.mInfo)
                    {
                        if (std::ranges::none_of(speakers, [&](const auto& speaker) {
                                return MWDialogue::Filter::matchesActor(speaker->getPtr(), info);
                            })) continue;
                        ++infos;
                        bytes += info.mResponse.size() + info.mResultScript.size();
                        if (admitted.mInfo.size() == MWScript::DialogueState::MaximumCatalogueInfos
                            || infos > 131072 || bytes > 64 * 1024 * 1024)
                            throw std::invalid_argument("Town dialogue content catalogue exceeds INFO/byte bounds");
                        for (const auto& sel : info.mSelects)
                            if (sel.mFunction == ESM::DialogueCondition::Function_Journal && !sel.mVariable.empty())
                                referencedJournals.insert(ESM::RefId::stringRefId(sel.mVariable));
                        admitted.mInfo.push_back(info);
                    }
                    if (admitted.mInfo.empty()) continue;
                    if (definition.dialogues.size() == MWScript::DialogueState::MaximumCatalogueRecords)
                        throw std::invalid_argument("Town dialogue content catalogue exceeds record bounds");
                    definition.dialogues.push_back(std::move(admitted));
                }
                for (const auto& record : loadout.store().get<ESM::Dialogue>())
                {
                    if (record.mType != ESM::Dialogue::Journal || !referencedJournals.contains(record.mId)) continue;
                    ESM::Dialogue admitted;
                    admitted.blank();
                    admitted.mId = record.mId; admitted.mStringId = record.mStringId; admitted.mType = record.mType;
                    for (const auto& info : record.mInfo)
                    {
                        ++infos;
                        bytes += info.mResponse.size() + info.mResultScript.size();
                        if (admitted.mInfo.size() == MWScript::DialogueState::MaximumCatalogueInfos
                            || infos > 131072 || bytes > 64 * 1024 * 1024)
                            throw std::invalid_argument("Town dialogue content catalogue exceeds INFO/byte bounds");
                        admitted.mInfo.push_back(info);
                    }
                    if (admitted.mInfo.empty()) continue;
                    if (definition.dialogues.size() == MWScript::DialogueState::MaximumCatalogueRecords)
                        throw std::invalid_argument("Town dialogue content catalogue exceeds record bounds");
                    definition.dialogues.push_back(std::move(admitted));
                }
                for (auto player : start.binding.mPlayers)
                { definition.character = player.value(); definitions.push_back(definition); }
            }

            if (!definitions.empty())
            {
                uint64_t campaign = 0;
                for (size_t i = 0; i < 8; ++i) campaign |= uint64_t(start.binding.mContent[i]) << (8 * i);
                start.binding.mPersonalScripts = std::make_shared<const PersonalScripts>(campaign, std::move(definitions), crypto);
            }

            start.binding.mStaticContainers = start.binding.mContainers.size();
            start.binding.mStaticNeighbors = start.binding.mNeighborMeleeSet.size();
            if (restoredCampaign)
            {
                if (restoredCampaign->dynamicActors.empty())
                    throw std::invalid_argument("Restored campaign missing dynamic actors image");
                auto actors = DynamicActorSet::restore(restoredCampaign->dynamicActors);
                if (start.binding.mPersonalScripts && start.binding.mPersonalScripts->encounters() && !actors.bodies.empty())
                    throw std::invalid_argument("Terminal encounter recovery cannot expand actor dependencies");
                std::vector<DynamicActorBody> bodies;
                for (const auto& body : actors.bodies) bodies.push_back(body.collision);
                if (updateStartupDemand && start.binding.mPersonalScripts && !restoredCampaign->personalScripts.empty())
                {
                    const auto restoredStories = start.binding.mPersonalScripts->restore(restoredCampaign->personalScripts);
                    std::vector<std::span<const char>> extraImages;
                    for (const auto& story : restoredStories)
                    {
                        if (story.activity && !story.activity->actorImage.empty())
                            extraImages.push_back(story.activity->actorImage);
                        for (const auto& foreign : story.foreignStates)
                            if (!foreign.isContainer && foreign.activity && !foreign.activity->actorImage.empty())
                                extraImages.push_back(foreign.activity->actorImage);
                    }
                    if (!extraImages.empty()) updateStartupDemand(extraImages);
                }
                auto fresh = start.binding.mCreateActorSet(bodies);
                if (!actors.bodies.empty() && DynamicActorSet::resources(*fresh) != actors.collisionResources)
                    throw std::invalid_argument("Summon collision resources changed on recovery");
                start.binding.mNavigatingActor->installActorSet(*fresh);
                bindDynamicActorSet(start.binding, actors);

                const size_t playerCount = start.binding.mPlayers.size();
                if (restoredCampaign->characterPlayers.size() != playerCount)
                    throw std::invalid_argument("Character campaign player count changed");
                for (size_t i = 0; i < playerCount; ++i)
                {
                    if (restoredCampaign->characterPlayers[i] != start.binding.mPlayers[i].value())
                        throw std::invalid_argument("Character campaign player binding changed");
                    if (restoredCampaign->characterProfiles[i].empty()) continue;
                    auto profile = decodeNativeCharacterProfile(start.binding.mPlayers[i], restoredCampaign->characterProfiles[i]);
                    auto character = constructNativeCharacter(profile,
                        *loadout.store().get<ESM::NPC>().find(start.binding.mActors[i].mBase), loadout.store());
                    start.binding.mCharacters[i] = std::move(profile);
                    bindCharacterResources(start.binding, i, std::make_shared<const ESM::NPC>(std::move(character.body)));
                    if (!std::ranges::equal(start.binding.mCharacterResources[i], restoredCampaign->characterResources[i]))
                        throw std::invalid_argument("Character resources changed on recovery");
                }
            }
            return start.binding;
        }

        Impl(Startup start, ContentManifestId manifest, CredentialCrypto& crypto, std::span<const std::byte> restored)
            : loadout(std::move(start.options)),
              environment(std::make_unique<Environment>(loadout, manifest, crypto, start.binding.mLootSeed, true)),
              inventory(loadout.store(), loadout.readers(), bind(start, loadout, crypto, scenes, restored), !restored.empty())
        {
            inventory.bindSunDamageScale([this](const CanonicalWorldState& world, ESM::RefId region) {
                return environment->sunDamageScale(world, region);
            });
            if (!restored.empty())
            {
                std::vector<ESM::RefId> references;
                for (const auto& playerActor : start.binding.mActors) references.push_back(playerActor.mBase);
                for (const auto& shared : start.binding.mContainers) references.push_back(shared.mBase);
                for (const auto& [id, record] : MWWorld::inventoryRecords(loadout.store())) references.push_back(record);
                for (const auto& [id, record] : MWWorld::inventorySoulRecords(loadout.store())) references.push_back(record);
                for (const auto& domain : start.binding.mAreas)
                    for (const auto& [identity, ref] : domain.mPlacements)
                        for (auto id : {ref.mRefID, ref.mOwner, ref.mSoul, ref.mFaction, ref.mKey, ref.mTrap})
                            if (!id.empty()) references.push_back(id);
                inventory.recover(restored, references);
            }
        }
    };

    InventoryHost::InventoryHost(const std::filesystem::path& descriptor, const ContentManifest& manifest,
        const PlayerIdentityRegistry& players, CredentialCrypto& crypto, std::span<const std::byte> restored)
        : mImpl(std::make_unique<Impl>(startup(descriptor, manifest, players), manifest.id(), crypto, restored))
    {
        const auto& binding = mImpl->inventory.characterBinding();
        for (size_t i = 0; i < binding.mPlayers.size(); ++i)
        {
            const auto* registered = players.characterProfile(binding.mPlayers[i]);
            if (!registered || (binding.mCharacters[i] ? *registered != *binding.mCharacters[i]
                : registered->lifecycle() == CharacterLifecycle::EstablishedCharacter))
                throw std::invalid_argument("Registered profile differs from committed native character");
        }
    }

    std::optional<CharacterContentCatalog> InventoryHost::characterContent(ContentManifestId manifest,
        Transform creation, Transform completion) const
    {
        const auto& binding = mImpl->inventory.characterBinding();
        const auto bound = [&](CellId cell) {
            return std::ranges::any_of(binding.mAreas, [cell](const auto& world) { return world.mCell == cell; });
        };
        if (!bound(creation.cell()) || !bound(completion.cell()))
            throw std::invalid_argument("Character safe point outside native domain");
        auto result = discoverNativeCharacterContent(manifest, creation, completion, binding.mStartingInventory, mImpl->loadout.store());
        if (!result) throw std::invalid_argument("Native character choice discovery unavailable or outside bounds");
        return result;
    }

    InventoryHost::~InventoryHost() = default;
    ServerApp::NativeEnvironmentService* InventoryHost::environment() noexcept { return mImpl->environment.get(); }
    ServerApp::NativeInventoryService& InventoryHost::service() noexcept { return mImpl->inventory; }
    const NativeLuaRuntime* InventoryHost::luaRuntime() const noexcept { return mImpl->inventory.luaRuntime(); }
    std::optional<InventoryHost::LuaRuntimeStatus> InventoryHost::luaRuntimeStatus() const noexcept
    {
        const auto* lua = mImpl->inventory.luaRuntime();
        if (!lua) return std::nullopt;
        return LuaRuntimeStatus{lua->admittedScriptCount(), lua->localObjectCount(),
            lua->committedTick(), lua->encodeCurrent().size()};
    }
}
