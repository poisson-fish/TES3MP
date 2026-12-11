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
#include <apps/openmw/mwworld/cellspaceid.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <apps/openmw/mwworld/class.hpp>
#include <apps/openmw/mwworld/placedrefid.hpp>
#include <apps/openmw/mwdialogue/filter.hpp>
#include <apps/openmw/mwclass/classes.hpp>
#include <components/debug/debuglog.hpp>
#include <components/esm3/loadacti.hpp>
#include <components/esm3/loadfact.hpp>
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
            std::string policyText;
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
            bool dynamicPlayers = false;
            {
                std::string token;
                if (!(in >> token))
                    throw std::invalid_argument("Native runtime players declaration missing");
                if (token == "auto")
                {
                    dynamicPlayers = true;
                    for (const auto& registered : players.records())
                        if (registered.claim.contentManifest == manifest.id())
                            playerIds.push_back(registered.claim.player);
                    std::ranges::sort(playerIds);
                    if (playerIds.size() > MaximumCanonicalPlayerEntities)
                        throw std::invalid_argument("Native runtime requires 0..256 registered players for manifest");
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
            ESM::RefId defaultPlayerActorBase;
            actorBases.reserve(playerCount);
            in >> std::ws;
            if (in.peek() == '"')
            {
                const auto base = record();
                defaultPlayerActorBase = base;
                actorBases.assign(playerCount, base);
            }
            else
            {
                size_t actorCount = 0;
                in >> actorCount;
                if (!in || actorCount != playerCount || actorCount == 0)
                    throw std::invalid_argument("Native runtime actor count must match player count");
                for (size_t i = 0; i < actorCount; ++i) actorBases.push_back(record());
            }
            if (playerCount == 0 && !(dynamicPlayers && !defaultPlayerActorBase.empty()))
                throw std::invalid_argument("Native runtime requires 1..256 registered players for manifest");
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
            const auto firstParsed = parseCellId(firstCellText);
            if (!in || !firstParsed || !manifest.contains(*firstParsed)
                || !matches(firstEngineCell, *firstParsed))
                throw std::invalid_argument("First native cell mapping invalid");

            key("areas");
            key("auto");

            std::vector<std::pair<ESM::RefId, CellId>> cells;
            cells.emplace_back(firstEngineCell, *firstParsed);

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
            binding.mDefaultPlayerActorBase = defaultPlayerActorBase;
            binding.mDynamicPlayers = dynamicPlayers && !defaultPlayerActorBase.empty();
            binding.mPlayerCasts.resize(playerCount);
            binding.mPlayerMelee.resize(playerCount);
            binding.mCharacters.resize(playerCount);
            binding.mCharacterResources.resize(playerCount);
            binding.mLootLevel = lootLevel;
            binding.mLootSeed = uint32_t(lootSeed);
            binding.mLevitationEnabled = levitationEnabled;
            binding.mAuthoredAi = authoredAi;
            binding.mNpcRespawnDelayTicks = respawnDelayTicks;
            binding.mNeighborLimit = MaximumCampaignActors;
            binding.mActorSelections.emplace();
            binding.mTeleportDoors.emplace();
            binding.mQuestItemSources = std::move(acquisitions);

            std::ostringstream policyStream;
            if (binding.mDynamicPlayers)
            {
                policyStream << "native-runtime-1-sparse-v1\n" << identity << "\nplayers:auto\nactor:"
                    << defaultPlayerActorBase << '\n';
            }
            else
            {
                policyStream << "native-runtime-1-sparse-v1\n" << identity << registration << '\n';
                for (const auto& base : actorBases) policyStream << base << '\n';
            }
            policyStream << lootLevel << ':' << lootSeed << '\n'
                << "respawn:" << respawnDelayTicks << "\nlevitation:" << levitationEnabled
                << "\nauthored-ai:" << authoredAi << "\nauto-stories:" << autoStories << '\n';
            for (const auto& item : startingItems)
                policyStream << "starting:" << item.record << ':' << item.count << ':'
                    << (item.slot ? int(*item.slot) : -1) << '\n';
            if (!sharedScript.empty())
            {
                policyStream << "shared-script:" << sharedScript << '\n';
                for (const auto& global : sharedGlobals) policyStream << "shared-global:" << global << '\n';
            }
            for (const auto& entry : personalScripts)
            {
                policyStream << "personal-story:" << entry.story << ':' << entry.script << '\n';
                for (const auto& [script, running] : entry.bank)
                    policyStream << "personal-member:" << script << ':' << running << '\n';
                for (const auto& global : entry.globals) policyStream << "personal-global:" << global << '\n';
                for (const auto& dialogue : entry.dialogues) policyStream << "personal-dialogue:" << dialogue << '\n';
            }
            for (const auto& route : binding.mQuestItemSources)
                policyStream << "acquisition:" << route.story << ':' << route.container << ':' << route.item << ':' << route.count << '\n';

            std::ostringstream semantic;
            semantic << "native-runtime-1\n" << identity << registration << '\n';
            for (const auto& base : actorBases) semantic << base << '\n';
            semantic << lootLevel << ':' << lootSeed << '\n'
                << "areas:auto\n"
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

            return {semantic.str(), policyStream.str(), std::move(options), std::move(binding), std::move(cells), navSettings,
                std::move(startingItems), sharedScript, std::move(sharedGlobals),
                std::move(personalScripts), autoStories};
        }
    }

    struct InventoryHost::Impl
    {
        struct DynamicHostState
        {
            std::vector<ESM::RefId> names;
            std::vector<CellId> wireCells;
            std::vector<std::unique_ptr<PlacementScene>> scenes;
            std::vector<std::optional<std::string>> fingerprints;
            std::vector<bool> placementAvailable;
            std::vector<bool> activeAreaFlags;
            std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>> processing;
            std::map<uint64_t, ESM::RefId> actorCells;
            std::vector<uint64_t> doors;
            std::vector<std::vector<ESM::RefId>> regions;
            std::map<ESM::RefId, size_t> cellToRegion;
            MWWorld::InteriorCellSpaceMap interiorSpaces;
            std::set<ESM::RefId> scannedDialogueNpcs;
            std::vector<BoundNpcPlacement> allBoundNpcs;
            std::vector<BoundContainerPlacement> allBoundContainers;
            std::vector<BoundActivatorPlacement> allBoundActivators;
            std::map<uint64_t, InventoryContainerBinding> allContainerBindings;
            std::map<uint64_t, InventoryContainerBinding> allActivatorBindings;
            std::vector<ESM::RefId> participants;
            uint64_t personalCampaignId = 1;
            std::optional<BoundCastAnimations> defaultPlayerCasts;
            std::optional<BoundHitAnimations> defaultPlayerHits;
            std::vector<PersonalScripts::Definition> storyTemplates;
        };

        Loadout loadout;
        std::shared_ptr<DynamicHostState> dynamicState = std::make_shared<DynamicHostState>();
        std::unique_ptr<Environment> environment;
        InventoryService inventory;

        static InventoryServiceBinding bind(Startup& start, Loadout& loadout, CredentialCrypto& crypto,
            std::shared_ptr<DynamicHostState> dyn, std::span<const std::byte> restored)
        {
            // Compute content/policy/runtime version hash (independent of visited cells!).
            {
                std::ostringstream policyMaterial;
                policyMaterial << start.policyText << '\n' << loadout.contentFingerprint() << '\n';
                for (const auto& sc : loadout.store().getLuaScriptsCfg().mScripts)
                    policyMaterial << "lua:" << sc.mScriptPath << ':' << sc.mFlags << '\n';
                const auto text = policyMaterial.str();
                CredentialDigest policyDigest;
                if (!crypto.sha256(std::as_bytes(std::span(text)), policyDigest))
                    throw std::runtime_error("Native policy/content binding digest unavailable");
                for (size_t i = 0; i < 32; ++i)
                    start.binding.mPolicyContentHash[i] = std::to_integer<unsigned char>(policyDigest.bytes[i]);
            }

            dyn->interiorSpaces = MWWorld::interiorCellSpaces(loadout.store());

            const auto wireCellFromEngine = [dyn](ESM::RefId engine) -> std::optional<CellId> {
                if (const auto* ext = engine.getIf<ESM::ESM3ExteriorCellRefId>())
                {
                    if (ext->getX() < -32768 || ext->getX() > 32767 || ext->getY() < -32768 || ext->getY() > 32767)
                        return std::nullopt;
                    return CellId::exterior(CellSpaceId::fromValue(MWWorld::DefaultExteriorCellSpaceId).value(),
                        ext->getX(), ext->getY());
                }
                if (!engine.is<ESM::StringRefId>() || engine.empty()) return std::nullopt;
                const uint64_t raw = MWWorld::interiorCellSpaceId(engine);
                if (!dyn->interiorSpaces.contains(raw)) return std::nullopt;
                return CellId::interior(CellSpaceId::fromValue(raw).value());
            };
            const auto engineCellFromWire = [dyn](CellId wire) -> std::optional<ESM::RefId> {
                if (const auto* ext = wire.asExterior())
                {
                    if (ext->worldspace().value() != MWWorld::DefaultExteriorCellSpaceId
                        || ext->gridX() < -32768 || ext->gridX() > 32767
                        || ext->gridY() < -32768 || ext->gridY() > 32767)
                        return std::nullopt;
                    return ESM::RefId::esm3ExteriorCell(ext->gridX(), ext->gridY());
                }
                if (const auto* intr = wire.asInterior())
                {
                    const auto found = dyn->interiorSpaces.find(intr->cellSpace().value());
                    if (found == dyn->interiorSpaces.end()) return std::nullopt;
                    return found->second;
                }
                return std::nullopt;
            };

            std::optional<SparseWorldSave> restoredSparse;
            if (!restored.empty())
            {
                if (restored.size() > MaximumNativeInventoryImageBytes)
                    throw std::invalid_argument("Native restored image exceeds bound");
                const std::span bytes(reinterpret_cast<const char*>(restored.data()), restored.size());
                if (!isSparseWorldSave(bytes))
                    throw std::invalid_argument("Open-world campaign requires TS3WLD01 sparse world save");
                restoredSparse = decodeSparseWorldSave(bytes, start.binding.mPolicyContentHash);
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

            std::vector<ESM::RefId>& names = dyn->names;
            std::vector<CellId>& wireCells = dyn->wireCells;
            std::set<ESM::RefId> uniqueNames;
            std::set<CellId> uniqueWire;
            const auto addInitialCell = [&](ESM::RefId name, CellId wire) {
                if (uniqueNames.contains(name) || uniqueWire.contains(wire)) return;
                uniqueNames.insert(name);
                uniqueWire.insert(wire);
                names.push_back(name);
                wireCells.push_back(wire);
            };
            const auto addInitialNeighborhood = [&](CellId center) {
                if (const auto eng = engineCellFromWire(center)) addInitialCell(*eng, center);
                if (const auto* ext = center.asExterior())
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            const int64_t gx = int64_t(ext->gridX()) + dx;
                            const int64_t gy = int64_t(ext->gridY()) + dy;
                            if (gx >= -32768 && gx <= 32767 && gy >= -32768 && gy <= 32767)
                            {
                                const auto w = CellId::exterior(ext->worldspace(), int32_t(gx), int32_t(gy));
                                if (const auto e = engineCellFromWire(w)) addInitialCell(*e, w);
                            }
                        }
            };
            for (const auto& [name, wire] : start.cells)
            {
                if (!uniqueNames.insert(name).second || !uniqueWire.insert(wire).second)
                    throw std::invalid_argument("Duplicate native area mapping");
                names.push_back(name);
                wireCells.push_back(wire);
            }
            std::set<CellId> spawnWireCells;
            {
                addInitialNeighborhood(start.cells.front().second);
                spawnWireCells = uniqueWire;
                if (restoredSparse)
                {
                    for (const auto& frame : restoredSparse->playerFrames)
                        if (frame.root) addInitialNeighborhood(frame.root->cell());
                    for (const auto& story : restoredSparse->personalStories)
                        if (story.sourceCell)
                            if (const auto eng = engineCellFromWire(*story.sourceCell))
                                addInitialCell(*eng, *story.sourceCell);
                    for (const auto& proj : restoredSparse->global.projectiles)
                        if (proj.cell)
                            if (const auto eng = engineCellFromWire(*proj.cell))
                                addInitialCell(*eng, *proj.cell);
                    for (const auto& arrow : restoredSparse->global.arrows)
                        if (!arrow.terminal && arrow.cell)
                            if (const auto eng = engineCellFromWire(*arrow.cell))
                                addInitialCell(*eng, *arrow.cell);
                    if (!restoredSparse->dynamicActorsBytes.empty())
                    {
                        const auto dynActors = DynamicActorSet::restore(restoredSparse->dynamicActorsBytes);
                        for (const auto& body : dynActors.bodies)
                            if (!body.collision.cell.empty())
                                if (const auto w = wireCellFromEngine(body.collision.cell))
                                    addInitialCell(body.collision.cell, *w);
                    }
                }
            }

            {
                auto model = std::make_shared<MWWorld::WorldModel>(loadout.store(), loadout.readers(), 1);
                start.binding.mIntervention = [model, dyn, wireCellFromEngine](
                    const Transform& player, ESM::RefId effect) -> std::optional<Transform> {
                    const auto origin = std::ranges::find(dyn->wireCells, player.cell());
                    if (origin == dyn->wireCells.end()) throw std::invalid_argument("Intervention player outside bound cells");
                    const auto& p = player.position();
                    const auto marker = MWWorld::closestInterventionMarker(*model,
                        dyn->names[size_t(origin - dyn->wireCells.begin())],
                        {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)},
                        ESM::RefId::stringRefId(effect == ESM::MagicEffect::DivineIntervention ? "divinemarker" : "templemarker"), 256);
                    if (marker.isEmpty()) return {};
                    const auto destEngine = marker.getCell()->getCell()->getId();
                    std::optional<CellId> destWire;
                    if (const auto destination = std::ranges::find(dyn->names, destEngine); destination != dyn->names.end())
                        destWire = dyn->wireCells[size_t(destination - dyn->names.begin())];
                    else
                        destWire = wireCellFromEngine(destEngine);
                    if (!destWire) throw std::invalid_argument("Intervention destination outside bound cells");
                    const auto& position = marker.getRefData().getPosition();
                    for (size_t axis = 0; axis < 3; ++axis)
                        if (!std::isfinite(position.pos[axis]) || std::abs(position.pos[axis]) > 1e7f
                            || !std::isfinite(position.rot[axis]))
                            throw std::invalid_argument("Intervention marker transform outside bounds");
                    const auto angle = [](float radians) {
                        double turns = -double(radians) / (2 * std::numbers::pi); turns -= std::floor(turns);
                        return Turn32::fromValue(uint32_t(uint64_t(std::llround(turns * 4294967296.0))));
                    };
                    return Transform(*destWire,
                        Position3(std::llround(double(position.pos[0]) * 1024), std::llround(double(position.pos[1]) * 1024),
                            std::llround(double(position.pos[2]) * 1024)),
                        Orientation3(angle(position.rot[0]), angle(position.rot[1]), angle(position.rot[2])));
                };
                start.binding.mPrisonMarker = [model, dyn, &loadout, wireCellFromEngine](
                    const Transform& player) -> std::optional<InventoryServiceBinding::PrisonDestination> {
                    const auto origin = std::ranges::find(dyn->wireCells, player.cell());
                    if (origin == dyn->wireCells.end()) return std::nullopt;
                    const auto& p = player.position();
                    const auto marker = MWWorld::closestInterventionMarker(*model,
                        dyn->names[size_t(origin - dyn->wireCells.begin())],
                        {float(double(p.x()) / 1024), float(double(p.y()) / 1024), float(double(p.z()) / 1024)},
                        ESM::RefId::stringRefId("prisonmarker"), 256);
                    if (marker.isEmpty()) return std::nullopt;
                    const auto destEngine = marker.getCell()->getCell()->getId();
                    std::optional<CellId> destWire;
                    if (const auto destination = std::ranges::find(dyn->names, destEngine); destination != dyn->names.end())
                        destWire = dyn->wireCells[size_t(destination - dyn->names.begin())];
                    else
                        destWire = wireCellFromEngine(destEngine);
                    if (!destWire) return std::nullopt;
                    const auto& position = marker.getRefData().getPosition();
                    for (size_t axis = 0; axis < 3; ++axis)
                        if (!std::isfinite(position.pos[axis]) || std::abs(position.pos[axis]) > 1e7f
                            || !std::isfinite(position.rot[axis]))
                            return std::nullopt;
                    const auto angle = [](float radians) {
                        double turns = -double(radians) / (2 * std::numbers::pi); turns -= std::floor(turns);
                        return Turn32::fromValue(uint32_t(uint64_t(std::llround(turns * 4294967296.0))));
                    };
                    InventoryServiceBinding::PrisonDestination out{
                        Transform(*destWire,
                            Position3(std::llround(double(position.pos[0]) * 1024),
                                std::llround(double(position.pos[1]) * 1024),
                                std::llround(double(position.pos[2]) * 1024)),
                            Orientation3(angle(position.rot[0]), angle(position.rot[1]), angle(position.rot[2]))),
                        std::nullopt,
                        *destWire
                    };
                    // Stock OpenMW links prisonmarker->getDestCell() to the interior holding the "stolen_goods" chest.
                    const ESM::RefId prisonInterior = marker.getCellRef().getDestCell();
                    const ESM::RefId chestCell = !prisonInterior.empty() ? prisonInterior : destEngine;
                    if (const auto chestWire = wireCellFromEngine(chestCell))
                    {
                        out.evidenceCell = *chestWire;
                        try
                        {
                            for (const auto& cont : loadout.placedContainers(chestCell))
                            {
                                if (cont.mRef.mRefID == ESM::RefId::stringRefId("stolen_goods"))
                                {
                                    out.evidenceChest = ContainerId::fromValue(cont.mIdentity);
                                    break;
                                }
                            }
                        }
                        catch (...) {}
                    }
                    return out;
                };
                for (const auto& record : loadout.store().get<ESM::Dialogue>())
                {
                    if (record.mType == ESM::Dialogue::Voice)
                        start.binding.mVoiceDialogues.push_back(record);
                    else if (record.mType == ESM::Dialogue::Persuasion)
                        start.binding.mPersuasionDialogues.push_back(record);
                }
            }

            dyn->scenes.resize(names.size());
            start.binding.mAreas.reserve(names.size());
            std::vector<std::vector<ESM::CellRef>> domains(names.size());
            dyn->fingerprints.resize(names.size());
            dyn->placementAvailable.assign(names.size(), true);
            dyn->activeAreaFlags.assign(names.size(), false);
            std::vector<size_t> actorCounts(names.size());
            auto& allBoundContainers = dyn->allBoundContainers;
            auto& allContainerBindings = dyn->allContainerBindings;
            auto& allBoundActivators = dyn->allBoundActivators;
            auto& allActivatorBindings = dyn->allActivatorBindings;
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
                    if (placed.mLeveled || !loadout.store().get<ESM::NPC>().search(placed.mRef.mRefID)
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
                if (const auto* resolvedCell = loadout.store().get<ESM::Cell>().search(cell))
                {
                    if (resolvedCell->isExterior() || resolvedCell->hasWater())
                    {
                        if (!std::isfinite(resolvedCell->mWater)) throw std::invalid_argument("Native cell water invalid");
                        world.mWaterLevel = resolvedCell->mWater;
                    }
                    world.mSunExposed = resolvedCell->isExterior() || (resolvedCell->mData.mFlags & ESM::Cell::QuasiEx);
                    world.mSunRegion = resolvedCell->mRegion;
                }
                else if (cell.is<ESM::ESM3ExteriorCellRefId>())
                {
                    world.mWaterLevel = 0.0f;
                    world.mSunExposed = true;
                }
                else
                    throw std::invalid_argument("Native interior cell absent from ESM store");
                for (const auto& item : loadout.placedItems(cell, MaximumGroundItemBaselineChunkItems, start.binding.mAuthoredAi))
                {
                    world.mPlacements.emplace_back(item.mIdentity, item.mRef);
                    placement << "\nworld-item:" << item.mIdentity << ':' << item.mRef.mRefID;
                }
                start.binding.mEngineCells.emplace(wireCell, cell);

                for (const auto& [id, ref] : world.mPlacements) domains[cellIndex].push_back(ref);
                world.mPlacement = [&loadout, dyn, wireCell, cell, domain = domains[cellIndex],
                    authoredAi = start.binding.mAuthoredAi](
                    const auto& actor, const auto& item, const auto& view, auto worldState) {
                    const auto it = std::ranges::find(dyn->wireCells, wireCell);
                    if (it == dyn->wireCells.end())
                        throw std::invalid_argument("Native placement cell is not admitted");
                    const size_t idx = size_t(it - dyn->wireCells.begin());
                    if (idx >= dyn->placementAvailable.size() || !dyn->placementAvailable[idx])
                        throw PlacementSceneUnavailable("Native item placement requires unavailable cell script services");
                    if (idx >= dyn->activeAreaFlags.size() || !dyn->activeAreaFlags[idx])
                        throw std::invalid_argument("Native cell is not active");
                    if (!dyn->scenes[idx])
                    {
                        try
                        {
                            auto built = std::make_unique<PlacementScene>(loadout, cell, domain);
                            if (!dyn->fingerprints[idx]) dyn->fingerprints[idx] = built->fingerprint();
                            else if (built->fingerprint() != *dyn->fingerprints[idx])
                                throw std::invalid_argument("Native cell resources changed after binding");
                            dyn->scenes[idx] = std::move(built);
                        }
                        catch (const PlacementSceneUnavailable& error)
                        {
                            if (!authoredAi) throw;
                            dyn->placementAvailable[idx] = false;
                            Log(Debug::Warning) << "Native item placement unavailable: " << error.what();
                            throw;
                        }
                    }
                    return dyn->scenes[idx]->resolve(actor, item, view, worldState);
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
                const auto discoveredTeleports = loadout.teleportDoors(cell, std::span<const ESM::RefId>{}, allowAdmittedLua);
                for (const auto& door : discoveredTeleports)
                {
                    auto& doors = *start.binding.mTeleportDoors;
                    const size_t limit = std::min<size_t>(65536, 128u * names.size());
                    if (doors.size() == limit)
                        throw std::invalid_argument("Native teleport campaign budget exceeded");
                    const auto destWire = wireCellFromEngine(door.mDestination);
                    if (!destWire || *destWire == wireCell) continue;
                    const auto& dest = door.mRef.mDoorDest;
                    const Position3 position(std::llround(double(door.mRef.mPos.pos[0]) * 1024),
                        std::llround(double(door.mRef.mPos.pos[1]) * 1024), std::llround(double(door.mRef.mPos.pos[2]) * 1024));
                    doors.push_back({door.mIdentity, wireCell, position,
                        Transform(*destWire,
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
            start.binding.mAreaActivity = [dyn](const auto& active) {
                dyn->activeAreaFlags = active;
                for (size_t i = 0; i < dyn->scenes.size(); ++i)
                    if (i >= active.size() || !active[i]) dyn->scenes[i].reset();
            };
            for (auto& scene : dyn->scenes) scene.reset();

            {
                auto& selections = *start.binding.mActorSelections;
                std::ranges::sort(selections, {}, &ActorSpawnSelection::mPlacement);
                validateActorSpawns(selections);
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
                auto& doors = dyn->doors;
                doors.reserve(start.binding.mDoors.size());
                for (const auto& door : start.binding.mDoors) doors.push_back(door.mId);
                std::ranges::sort(doors);

                std::vector<InventoryContainerBinding> neighborOwners;
                for (const auto& value : start.binding.mContainers)
                    if (value.mId != owner.mId && isActor(value)) neighborOwners.push_back(value);
                std::ranges::sort(neighborOwners, {}, [](const auto& value) { return value.mId.value(); });

                dyn->regions = actorProcessingRegions(names);
                dyn->cellToRegion.clear();
                for (size_t r = 0; r < dyn->regions.size(); ++r)
                    for (auto cell : dyn->regions[r]) dyn->cellToRegion.emplace(cell, r);
                std::map<CellId, ESM::RefId> wireToEngine;
                for (size_t i = 0; i < names.size(); ++i) wireToEngine.emplace(wireCells[i], names[i]);
                auto& processing = dyn->processing;
                auto& actorCells = dyn->actorCells;
                const auto addProcessing = [&](const InventoryContainerBinding& actor) {
                    const auto cell = wireToEngine.at(actor.mCell);
                    actorCells.emplace(actor.mId.value(), cell);
                    processing.emplace_back(actor.mId.value(), dyn->regions.at(dyn->cellToRegion.at(cell)));
                };
                const size_t playerCount = start.binding.mPlayers.size();
                addProcessing(owner);
                for (const auto& adjacent : neighborOwners) addProcessing(adjacent);
                start.binding.mBoundHits.emplace(processing.size() + playerCount);

                const auto createScene = [&loadout, dyn, authoredAi = start.binding.mAuthoredAi,
                    navSettings = start.navSettings, homeDestination](
                    std::span<const DynamicActorBody> dynamic = {}, const ActorGeometryDemand& demand = {}) {
                    auto domains = dyn->processing;
                    ActorGeometryDemand effective = demand;
                    for (const auto& body : dynamic)
                    {
                        auto cells = std::vector{body.cell};
                        if (body.cell.is<ESM::ESM3ExteriorCellRefId>())
                            if (const auto found = dyn->cellToRegion.find(body.cell); found != dyn->cellToRegion.end())
                                cells = dyn->regions[found->second];
                        domains.emplace_back(body.actor, std::move(cells));
                        effective.actorCells.emplace(body.actor, body.cell);
                    }
                    auto scene = std::make_shared<InteriorActorScene>(loadout, domains,
                        "meshes/base_anim.nif", "meshes/base_animkna.nif", dynamic, dyn->names, effective);
                    scene->bindDoors(dyn->doors, true);
                    scene->enableMovementEffects();
                    scene->enableNavigation(navSettings);
                    if (authoredAi) scene->enableAuthoredAi();
                    else scene->travelTo(homeDestination, false);
                    return scene;
                };

                ActorGeometryDemand startupDemand;
                std::shared_ptr<std::vector<std::vector<char>>> sparseWitnessStorage;
                {
                    std::vector<ESM::RefId> initialActive;
                    if (!start.binding.mAuthoredAi)
                    {
                        const auto ownerWire = owner.mCell;
                        for (size_t i = 0; i < names.size(); ++i)
                            if (sharesCellNeighborhood(ownerWire, wireCells[i]))
                                initialActive.push_back(names[i]);
                    }
                    if (restoredSparse)
                    {
                        sparseWitnessStorage = std::make_shared<std::vector<std::vector<char>>>();
                        for (const auto& [cid, blob] : restoredSparse->cellBlobs)
                        {
                            if (!uniqueWire.contains(cid)) continue;
                            const auto decoded = decodeSavedCellState(blob);
                            for (const auto& npc : decoded.npcs)
                                if (!npc.actorSceneImage.empty())
                                    sparseWitnessStorage->push_back(npc.actorSceneImage);
                        }
                        for (const auto& d : restoredSparse->global.dynamicActorStates)
                            if (!d.actorSceneImage.empty())
                                sparseWitnessStorage->push_back(d.actorSceneImage);
                        for (const auto& f : restoredSparse->playerFrames)
                            if (!f.image.empty())
                                sparseWitnessStorage->push_back(f.image);
                        std::vector<std::span<const char>> extraSpans;
                        extraSpans.reserve(sparseWitnessStorage->size());
                        for (const auto& img : *sparseWitnessStorage) extraSpans.push_back(img);
                        startupDemand = InteriorActorScene::savedWitnessDemand({}, initialActive, names, actorCells, extraSpans);
                    }
                    else
                    {
                        startupDemand.filtered = true;
                        startupDemand.activeCells = std::move(initialActive);
                        startupDemand.actorCells = actorCells;
                    }
                }
                auto scene = createScene({}, startupDemand);
                auto liveDemand = std::make_shared<ActorGeometryDemand>(startupDemand);
                if (restoredSparse && sparseWitnessStorage)
                {
                    std::vector<ESM::RefId> baseActive = startupDemand.activeCells;
                    updateStartupDemand = [liveDemand, baseActive = std::move(baseActive), dyn,
                        sparseWitnessStorage](std::span<const std::span<const char>> extraImages) {
                        std::vector<std::span<const char>> combined;
                        combined.reserve(sparseWitnessStorage->size() + extraImages.size());
                        for (const auto& img : *sparseWitnessStorage) combined.push_back(img);
                        for (const auto& img : extraImages) combined.push_back(img);
                        *liveDemand = InteriorActorScene::savedWitnessDemand({}, baseActive, dyn->names, dyn->actorCells, combined);
                    };
                }
                auto hasStreamedOnce = std::make_shared<bool>(false);
                start.binding.mCreateActorSet = [createScene, sceneWeak = std::weak_ptr<InteriorActorScene>(scene),
                    dyn, liveDemand, hasStreamedOnce](
                    std::span<const DynamicActorBody> dynamic) {
                    if (*hasStreamedOnce)
                        if (auto live = sceneWeak.lock(); live && live->loaded())
                            return createScene(dynamic, live->currentDemand(dyn->actorCells));
                    auto demand = *liveDemand;
                    demand.actorCells = dyn->actorCells;
                    return createScene(dynamic, demand);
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
                if (start.binding.mDynamicPlayers && !start.binding.mDefaultPlayerActorBase.empty())
                {
                    dyn->defaultPlayerCasts = scene->bindCastAnimations(start.binding.mDefaultPlayerActorBase);
                    dyn->defaultPlayerHits = scene->bindHitAnimations(start.binding.mDefaultPlayerActorBase, true);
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
                            std::optional<BoundCastAnimations> casts;
                            try
                            {
                                casts = fresh->bindCastAnimations(body.collision.record);
                            }
                            catch (const std::exception&)
                            {
                                if (body.casting) throw;
                            }
                            if (body.casting)
                            {
                                const auto& cast = *body.casting;
                                const auto timing = casts->ranges.at(cast.range);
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

                start.binding.mGeometryActivity = [scene, createScene, dyn, liveDemand, hasStreamedOnce, &loadout,
                    navSettings = start.navSettings, authoredAi = start.binding.mAuthoredAi, homeDestination,
                    retained = std::vector<bool>{}](const std::vector<bool>& active,
                    const DynamicActorSet& actors, const ActorSceneWorld& world,
                    std::span<const ActorSceneDoor> activeDoors,
                    std::span<const std::span<const char>> extraImages) mutable {
                    std::vector<ESM::RefId> demanded;
                    for (size_t i = 0; i < active.size(); ++i) if (active[i]) demanded.push_back(dyn->names.at(i));
                    if (active == retained && (!scene->loaded() || scene->geometryMatches(demanded))) return;
                    if (demanded.empty())
                        scene->unload();
                    else
                    {
                        if (demanded.size() > MaxActiveProcessingCells)
                            throw std::invalid_argument("Active cell residency demand exceeds processing budget");
                        std::vector<DynamicActorBody> bodies;
                        for (const auto& body : actors.bodies) bodies.push_back(body.collision);
                        auto demand = scene->demandFor(demanded, dyn->actorCells, dyn->names, extraImages);
                        auto domains = dyn->processing;
                        ActorGeometryDemand effective = demand;
                        for (const auto& body : bodies)
                        {
                            auto cells = std::vector{body.cell};
                            if (body.cell.is<ESM::ESM3ExteriorCellRefId>())
                                if (const auto found = dyn->cellToRegion.find(body.cell); found != dyn->cellToRegion.end())
                                    cells = dyn->regions[found->second];
                            domains.emplace_back(body.actor, std::move(cells));
                            effective.actorCells.emplace(body.actor, body.cell);
                        }
                        if (!scene->applyGeometryDemand(loadout, domains, "meshes/base_anim.nif", "meshes/base_animkna.nif",
                                bodies, dyn->names, effective, dyn->doors, navSettings, authoredAi, homeDestination, world, activeDoors))
                        {
                            auto fresh = createScene(bodies, demand);
                            if (fresh->fingerprint() != scene->fingerprint()
                                || (!bodies.empty() && DynamicActorSet::resources(*fresh) != actors.collisionResources))
                                throw std::invalid_argument("Streamed collision resources changed after binding");
                            fresh->replaceWorld(world);
                            scene->copyPlayersTo(loadout, *fresh);
                            auto restoredStep = fresh->prepareRestore(scene->image(), activeDoors);
                            fresh->install(*restoredStep);
                            fresh->transferExteriorNavigatorsFrom(*scene);
                            scene->installActorSet(*fresh);
                        }
                        *liveDemand = std::move(demand);
                        *hasStreamedOnce = true;
                    }
                    retained = active;
                };

                {
                    const bool allowAdmittedLua = !loadout.store().getLuaScriptsCfg().mScripts.empty();
                    start.binding.mDiscoverCell = [&loadout, dyn, engineCellFromWire, wireCellFromEngine,
                        authoredAi = start.binding.mAuthoredAi, autoStories = start.autoStories,
                        sharedScript = start.sharedScript, allowAdmittedLua, isInitialCorpseRecord](
                        CellId wireCell) -> std::optional<InventoryServiceBinding::DiscoveredCell> {
                        const auto engineOpt = engineCellFromWire(wireCell);
                        if (!engineOpt) return std::nullopt;
                        const auto cell = *engineOpt;
                        InventoryServiceBinding::DiscoveredCell out{ wireCell, cell,
                            InventoryServiceBinding::WorldItems{ wireCell, {} } };

                        const auto placedBinding = [wireCell](const Loadout::PlacedInventory& placed) {
                            const auto& p = placed.mRef.mPos.pos;
                            return InventoryContainerBinding{ ContainerId::fromValue(placed.mIdentity).value(), wireCell,
                                Position3(std::llround(double(p[0]) * 1024), std::llround(double(p[1]) * 1024),
                                    std::llround(double(p[2]) * 1024)), placed.mRef.mRefID, placed.mRef };
                        };

                        auto references = loadout.placedActors(cell);
                        for (const auto& placed : references)
                        {
                            if (placed.mLeveled || !loadout.store().get<ESM::NPC>().search(placed.mRef.mRefID)
                                || isInitialCorpseRecord(placed.mRef.mRefID))
                                continue;
                            const auto& p = placed.mRef.mPos.pos;
                            out.crimeWitnesses.push_back({ placed.mIdentity, wireCell,
                                Position3(std::llround(double(p[0]) * 1024), std::llround(double(p[1]) * 1024),
                                    std::llround(double(p[2]) * 1024)), placed.mRef.mRefID, placed.mRef.mPos.rot[2] });
                        }
                        const auto admittedScriptedNpc = [&](const Loadout::PlacedInventory& ref) {
                            if (!ref.mScripted || ref.mLeveled) return false;
                            const auto* npc = loadout.store().get<ESM::NPC>().search(ref.mRef.mRefID);
                            if (!npc || npc->mScript.empty() || !loadout.store().get<ESM::Script>().search(npc->mScript))
                                return false;
                            return authoredAi || autoStories || sharedScript == npc->mScript || MWWorld::passiveScriptedNpc(npc->mScript);
                        };
                        for (auto it = references.begin(); it != references.end(); )
                        {
                            const auto& ref = *it;
                            if (ref.mLeveled)
                            {
                                if (!authoredAi)
                                    throw std::invalid_argument("Dynamic cell actor requires unsupported leveled services");
                                out.actorSpawns.push_back({ ref.mIdentity, 0 });
                                out.world.mActorSpawns.push_back({ ref.mIdentity, 0 });
                                it = references.erase(it);
                                continue;
                            }
                            if (ref.mScripted && !admittedScriptedNpc(ref))
                            {
                                if (!authoredAi)
                                    throw std::invalid_argument("Dynamic cell actor requires unsupported script services");
                                it = references.erase(it);
                                continue;
                            }
                            ++it;
                        }
                        for (const auto& placed : references)
                        {
                            const size_t idx = out.containers.size();
                            out.containers.push_back(placedBinding(placed));
                            const bool living = (loadout.store().get<ESM::NPC>().search(placed.mRef.mRefID)
                                && !isInitialCorpseRecord(placed.mRef.mRefID))
                                || loadout.store().get<ESM::Creature>().search(placed.mRef.mRefID);
                            if (living) out.livingActorIndices.push_back(idx);
                        }
                        for (const auto& container : loadout.placedContainers(cell))
                        {
                            const auto* cont = loadout.store().get<ESM::Container>().search(container.mRef.mRefID);
                            const auto bound = placedBinding(container);
                            out.allContainers.push_back(bound);
                            if ((container.mScripted && !(cont && MWWorld::passiveScriptedContainer(cont->mScript)))
                                || !container.mRef.mTrap.empty() || !container.mRef.mKey.empty())
                            {
                                if (!authoredAi) continue;
                                continue;
                            }
                            out.containers.push_back(bound);
                        }
                        for (const auto& act : loadout.placedActivators(cell))
                            out.activators.push_back(placedBinding(act));

                        if (const auto* resolvedCell = loadout.store().get<ESM::Cell>().search(cell))
                        {
                            if (resolvedCell->isExterior() || resolvedCell->hasWater())
                            {
                                if (!std::isfinite(resolvedCell->mWater))
                                    throw std::invalid_argument("Dynamic cell water invalid");
                                out.world.mWaterLevel = resolvedCell->mWater;
                            }
                            out.world.mSunExposed = resolvedCell->isExterior() || (resolvedCell->mData.mFlags & ESM::Cell::QuasiEx);
                            out.world.mSunRegion = resolvedCell->mRegion;
                        }
                        else if (cell.is<ESM::ESM3ExteriorCellRefId>())
                        {
                            out.world.mWaterLevel = 0.0f;
                            out.world.mSunExposed = true;
                        }
                        std::vector<ESM::CellRef> itemDomain;
                        for (const auto& item : loadout.placedItems(cell, MaximumGroundItemBaselineChunkItems, authoredAi))
                        {
                            out.world.mPlacements.emplace_back(item.mIdentity, item.mRef);
                            itemDomain.push_back(item.mRef);
                        }
                        const size_t newCellIdx = dyn->names.size(); // resolved lazily after push into dyn->names
                        out.world.mPlacement = [&loadout, dyn, wireCell, cell, domain = std::move(itemDomain), authoredAi](
                            const auto& actor, const auto& item, const auto& view, auto worldState) {
                            const auto it = std::ranges::find(dyn->wireCells, wireCell);
                            if (it == dyn->wireCells.end()) throw std::invalid_argument("Dynamic placement cell unbound");
                            const size_t idx = size_t(it - dyn->wireCells.begin());
                            if (idx >= dyn->placementAvailable.size() || !dyn->placementAvailable[idx])
                                throw PlacementSceneUnavailable("Native item placement requires unavailable cell script services");
                            if (idx >= dyn->activeAreaFlags.size() || !dyn->activeAreaFlags[idx])
                                throw std::invalid_argument("Native cell is not active");
                            if (!dyn->scenes[idx])
                            {
                                try
                                {
                                    auto built = std::make_unique<PlacementScene>(loadout, cell, domain);
                                    if (!dyn->fingerprints[idx]) dyn->fingerprints[idx] = built->fingerprint();
                                    else if (built->fingerprint() != *dyn->fingerprints[idx])
                                        throw std::invalid_argument("Native cell resources changed after binding");
                                    dyn->scenes[idx] = std::move(built);
                                }
                                catch (const PlacementSceneUnavailable&)
                                {
                                    if (!authoredAi) throw;
                                    dyn->placementAvailable[idx] = false;
                                    throw;
                                }
                            }
                            return dyn->scenes[idx]->resolve(actor, item, view, worldState);
                        };
                        (void)newCellIdx;

                        for (const auto& door : loadout.ordinaryDoors(cell, 128, allowAdmittedLua))
                            out.doors.push_back({ door.mIdentity, wireCell, door.mRef });
                        const auto angle = [](float radians) {
                            double turns = -double(radians) / (2 * std::numbers::pi);
                            turns -= std::floor(turns);
                            return Turn32::fromValue(uint32_t(uint64_t(std::llround(turns * 4294967296.0))));
                        };
                        for (const auto& door : loadout.teleportDoors(cell, std::span<const ESM::RefId>{}, allowAdmittedLua))
                        {
                            const auto destWire = wireCellFromEngine(door.mDestination);
                            if (!destWire || *destWire == wireCell) continue;
                            const auto& dest = door.mRef.mDoorDest;
                            const Position3 position(std::llround(double(door.mRef.mPos.pos[0]) * 1024),
                                std::llround(double(door.mRef.mPos.pos[1]) * 1024),
                                std::llround(double(door.mRef.mPos.pos[2]) * 1024));
                            out.teleportDoors.push_back({ door.mIdentity, wireCell, position,
                                Transform(*destWire,
                                    Position3(std::llround(double(dest.pos[0]) * 1024),
                                        std::llround(double(dest.pos[1]) * 1024),
                                        std::llround(double(dest.pos[2]) * 1024)),
                                    Orientation3(angle(dest.rot[0]), angle(dest.rot[1]), angle(dest.rot[2]))) });
                        }
                        return out;
                    };

                    start.binding.mRebuildSceneForCells = [&loadout, dyn, scene, createScene, liveDemand, hasStreamedOnce](
                        std::span<const ESM::RefId> newEngineCells,
                        std::span<const CellId> newWireCells,
                        std::span<const std::pair<uint64_t, ESM::RefId>> newLivingActors,
                        std::span<const std::pair<uint64_t, ESM::RefId>> newLivingBases,
                        std::span<const uint64_t> newDoorIds,
                        const DynamicActorSet& dynamicActors,
                        const ActorSceneWorld& world,
                        std::span<const ActorSceneDoor> activeDoors,
                        const std::map<uint64_t, std::vector<char>>& restoredActorImages)
                        -> InventoryServiceBinding::SceneCellAddition {
                        // Snapshot committed live NPC images before extending tables.
                        const size_t oldStaticActors = dyn->processing.size();
                        std::vector<std::vector<char>> existingActorImages;
                        existingActorImages.reserve(oldStaticActors);
                        existingActorImages.push_back(scene->selectedImage());
                        for (size_t i = 1; i < oldStaticActors; ++i)
                            existingActorImages.push_back(scene->neighborImage(i - 1));
                        std::vector<std::vector<char>> existingDynamicImages;
                        for (size_t d = 0; d < dynamicActors.bodies.size(); ++d)
                            existingDynamicImages.push_back(scene->neighborImage(oldStaticActors - 1 + d));

                        // Capture current geometry demand before extending and include newly admitted
                        // cells when the scene is live so synchronizeCells does not immediately trigger
                        // a second full exterior region rebuild in mGeometryActivity.
                        auto demand = (*hasStreamedOnce && scene->loaded())
                            ? scene->currentDemand(dyn->actorCells) : *liveDemand;
                        if (scene->loaded() && demand.filtered && !demand.activeCells.empty())
                        {
                            for (const auto& newCell : newEngineCells)
                                if (demand.activeCells.size() < MaxActiveProcessingCells
                                    && std::ranges::find(demand.activeCells, newCell) == demand.activeCells.end())
                                    demand.activeCells.push_back(newCell);
                        }

                        // Stage copies of dyn tables so failure leaves dyn untouched.
                        auto stagedNames = dyn->names;
                        auto stagedWire = dyn->wireCells;
                        auto stagedActorCells = dyn->actorCells;
                        auto stagedDoors = dyn->doors;
                        stagedNames.insert(stagedNames.end(), newEngineCells.begin(), newEngineCells.end());
                        stagedWire.insert(stagedWire.end(), newWireCells.begin(), newWireCells.end());
                        for (const auto& [aid, acell] : newLivingActors)
                            stagedActorCells.emplace(aid, acell);
                        stagedDoors.insert(stagedDoors.end(), newDoorIds.begin(), newDoorIds.end());
                        std::ranges::sort(stagedDoors);
                        stagedDoors.erase(std::unique(stagedDoors.begin(), stagedDoors.end()), stagedDoors.end());

                        auto stagedRegions = actorProcessingRegions(stagedNames);
                        std::map<ESM::RefId, size_t> stagedCellToRegion;
                        for (size_t r = 0; r < stagedRegions.size(); ++r)
                            for (auto c : stagedRegions[r]) stagedCellToRegion.emplace(c, r);
                        std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>> stagedProcessing;
                        stagedProcessing.reserve(dyn->processing.size() + newLivingActors.size());
                        for (const auto& [aid, oldCells] : dyn->processing)
                            stagedProcessing.emplace_back(aid, stagedRegions.at(stagedCellToRegion.at(stagedActorCells.at(aid))));
                        for (const auto& [aid, acell] : newLivingActors)
                            stagedProcessing.emplace_back(aid, stagedRegions.at(stagedCellToRegion.at(acell)));

                        // Commit updated tables temporarily (restored if scene construction throws).
                        struct DynRollback
                        {
                            DynamicHostState& target;
                            std::vector<ESM::RefId> names;
                            std::vector<CellId> wireCells;
                            std::map<uint64_t, ESM::RefId> actorCells;
                            std::vector<uint64_t> doors;
                            std::vector<std::vector<ESM::RefId>> regions;
                            std::map<ESM::RefId, size_t> cellToRegion;
                            std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>> processing;
                            bool committed = false;
                            ~DynRollback()
                            {
                                if (committed) return;
                                target.names = std::move(names);
                                target.wireCells = std::move(wireCells);
                                target.actorCells = std::move(actorCells);
                                target.doors = std::move(doors);
                                target.regions = std::move(regions);
                                target.cellToRegion = std::move(cellToRegion);
                                target.processing = std::move(processing);
                            }
                        } guard{ *dyn, dyn->names, dyn->wireCells, dyn->actorCells, dyn->doors,
                            dyn->regions, dyn->cellToRegion, dyn->processing };

                        dyn->names = std::move(stagedNames);
                        dyn->wireCells = std::move(stagedWire);
                        dyn->actorCells = std::move(stagedActorCells);
                        dyn->doors = std::move(stagedDoors);
                        dyn->regions = std::move(stagedRegions);
                        dyn->cellToRegion = std::move(stagedCellToRegion);
                        dyn->processing = std::move(stagedProcessing);

                        std::vector<std::span<const char>> witnessSpans;
                        witnessSpans.reserve(existingActorImages.size() + restoredActorImages.size() + existingDynamicImages.size());
                        for (const auto& img : existingActorImages) if (!img.empty()) witnessSpans.push_back(img);
                        for (const auto& [pid, img] : restoredActorImages) if (!img.empty()) witnessSpans.push_back(img);
                        for (const auto& img : existingDynamicImages) if (!img.empty()) witnessSpans.push_back(img);
                        demand = InteriorActorScene::savedWitnessDemand({}, demand.activeCells, dyn->names, dyn->actorCells, witnessSpans);
                        std::vector<DynamicActorBody> bodies;
                        for (const auto& b : dynamicActors.bodies) bodies.push_back(b.collision);
                        auto fresh = createScene(bodies, demand);
                        fresh->replaceWorld(world);

                        // Join all actor images in O(N) and restore in a single pass.
                        std::vector<std::vector<char>> combinedImages;
                        combinedImages.reserve(oldStaticActors + newLivingActors.size() + existingDynamicImages.size());
                        for (const auto& img : existingActorImages) combinedImages.push_back(img);
                        for (size_t k = 0; k < newLivingActors.size(); ++k)
                        {
                            if (const auto it = restoredActorImages.find(newLivingActors[k].first);
                                it != restoredActorImages.end() && !it->second.empty())
                                combinedImages.push_back(it->second);
                            else
                                combinedImages.push_back(fresh->neighborImage(oldStaticActors - 1 + k));
                        }
                        for (const auto& img : existingDynamicImages) combinedImages.push_back(img);
                        if (!combinedImages.empty())
                        {
                            constexpr uint64_t SceneNeighborMagic = 0x31524f424847494eull;
                            auto joined = combinedImages.back();
                            for (size_t i = combinedImages.size() - 1; i-- > 0; )
                            {
                                const auto& head = combinedImages[i];
                                std::vector<char> next;
                                next.reserve(24 + head.size() + joined.size());
                                const auto putW = [&](uint64_t w) {
                                    for (unsigned b = 0; b < 8; ++b) next.push_back(static_cast<char>((w >> (8 * b)) & 0xffu));
                                };
                                putW(SceneNeighborMagic);
                                putW(head.size());
                                putW(joined.size());
                                next.insert(next.end(), head.begin(), head.end());
                                next.insert(next.end(), joined.begin(), joined.end());
                                joined = std::move(next);
                            }
                            auto prep = fresh->prepareRestore(joined, activeDoors);
                            fresh->install(*prep);
                        }
                        scene->copyPlayersTo(loadout, *fresh);

                        InventoryServiceBinding::SceneCellAddition result;
                        result.newHits.reserve(newLivingBases.size());
                        result.newMelee.reserve(newLivingBases.size());
                        for (const auto& [pid, base] : newLivingBases)
                        {
                            result.newHits.push_back(fresh->bindHitAnimations(base, true));
                            result.newCasts.emplace(pid, fresh->bindCastAnimations(base));
                            result.newMelee.push_back([scene, actor = base,
                                cache = std::map<std::pair<ESM::RefId, std::string>, MeleeAnimation>{}]
                                (const ESM::Weapon* weapon, std::string_view direction) mutable {
                                const std::string mode(direction.empty() ? std::string_view("chop") : direction);
                                const auto key = std::pair{ weapon ? weapon->mId : ESM::RefId{}, mode };
                                if (const auto found = cache.find(key); found != cache.end()) return found->second;
                                if (cache.size() >= 3 * (PlainEquipmentValues::MaxItems + 1))
                                    throw std::invalid_argument("Dynamic neighbor animation cache exceeded bound");
                                return cache.emplace(key, scene->bindWeaponMeleeAnimation(actor, weapon, mode)).first->second;
                            });
                        }

                        // Extend PlacementScene auxiliary slots to match dyn->names.size().
                        dyn->scenes.resize(dyn->names.size());
                        dyn->fingerprints.resize(dyn->names.size());
                        dyn->placementAvailable.resize(dyn->names.size(), true);
                        dyn->activeAreaFlags.resize(dyn->names.size(), false);
                        *liveDemand = std::move(demand);
                        guard.committed = true;
                        result.scene = std::move(fresh);
                        return result;
                    };

                    start.binding.mRebuildSceneAfterEviction = [&loadout, dyn, scene, createScene, liveDemand, hasStreamedOnce](
                        std::span<const CellId> evictedWireCells,
                        std::span<const ESM::RefId> evictedEngineCells,
                        std::span<const uint64_t> evictedLivingActors,
                        std::span<const uint64_t> evictedDoorIds,
                        const DynamicActorSet& dynamicActors,
                        const ActorSceneWorld& world,
                        std::span<const ActorSceneDoor> activeDoors) -> std::shared_ptr<InteriorActorScene> {
                        const std::set<CellId> evictWireSet(evictedWireCells.begin(), evictedWireCells.end());
                        const std::set<ESM::RefId> evictEngineSet(evictedEngineCells.begin(), evictedEngineCells.end());
                        const std::set<uint64_t> evictActorSet(evictedLivingActors.begin(), evictedLivingActors.end());
                        const std::set<uint64_t> evictDoorSet(evictedDoorIds.begin(), evictedDoorIds.end());

                        const size_t oldStaticActors = dyn->processing.size();
                        std::vector<std::vector<char>> survivingActorImages;
                        survivingActorImages.reserve(oldStaticActors + dynamicActors.bodies.size());
                        for (size_t i = 0; i < oldStaticActors; ++i)
                        {
                            if (evictActorSet.contains(dyn->processing[i].first)) continue;
                            survivingActorImages.push_back(i == 0 ? scene->selectedImage() : scene->neighborImage(i - 1));
                        }
                        for (size_t d = 0; d < dynamicActors.bodies.size(); ++d)
                            survivingActorImages.push_back(scene->neighborImage(oldStaticActors - 1 + d));

                        auto demand = (*hasStreamedOnce && scene->loaded())
                            ? scene->currentDemand(dyn->actorCells) : *liveDemand;

                        // Stage compacted dyn tables before constructing the replacement scene.
                        std::vector<ESM::RefId> stagedNames;
                        std::vector<CellId> stagedWire;
                        std::vector<std::unique_ptr<PlacementScene>> stagedScenes;
                        std::vector<std::optional<std::string>> stagedFingerprints;
                        std::vector<bool> stagedPlacementAvailable;
                        std::vector<bool> stagedActiveAreaFlags;
                        stagedNames.reserve(dyn->names.size());
                        stagedWire.reserve(dyn->wireCells.size());
                        for (size_t i = 0; i < dyn->wireCells.size(); ++i)
                        {
                            if (evictWireSet.contains(dyn->wireCells[i])) continue;
                            stagedNames.push_back(dyn->names[i]);
                            stagedWire.push_back(dyn->wireCells[i]);
                            stagedFingerprints.push_back(i < dyn->fingerprints.size() ? dyn->fingerprints[i] : std::nullopt);
                            stagedPlacementAvailable.push_back(i < dyn->placementAvailable.size() ? dyn->placementAvailable[i] : true);
                            stagedActiveAreaFlags.push_back(i < dyn->activeAreaFlags.size() ? dyn->activeAreaFlags[i] : false);
                        }
                        stagedScenes.resize(stagedNames.size());

                        std::map<uint64_t, ESM::RefId> stagedActorCells;
                        for (const auto& [aid, acell] : dyn->actorCells)
                            if (!evictActorSet.contains(aid)) stagedActorCells.emplace(aid, acell);

                        std::vector<uint64_t> stagedDoors;
                        stagedDoors.reserve(dyn->doors.size());
                        for (uint64_t did : dyn->doors)
                            if (!evictDoorSet.contains(did)) stagedDoors.push_back(did);

                        auto stagedRegions = actorProcessingRegions(stagedNames);
                        std::map<ESM::RefId, size_t> stagedCellToRegion;
                        for (size_t r = 0; r < stagedRegions.size(); ++r)
                            for (auto c : stagedRegions[r]) stagedCellToRegion.emplace(c, r);
                        std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>> stagedProcessing;
                        stagedProcessing.reserve(dyn->processing.size());
                        for (const auto& [aid, oldCells] : dyn->processing)
                        {
                            if (evictActorSet.contains(aid)) continue;
                            stagedProcessing.emplace_back(aid, stagedRegions.at(stagedCellToRegion.at(stagedActorCells.at(aid))));
                        }

                        struct DynEvictRollback
                        {
                            DynamicHostState& target;
                            std::vector<ESM::RefId> names;
                            std::vector<CellId> wireCells;
                            std::map<uint64_t, ESM::RefId> actorCells;
                            std::vector<uint64_t> doors;
                            std::vector<std::vector<ESM::RefId>> regions;
                            std::map<ESM::RefId, size_t> cellToRegion;
                            std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>> processing;
                            bool committed = false;
                            ~DynEvictRollback()
                            {
                                if (committed) return;
                                target.names = std::move(names);
                                target.wireCells = std::move(wireCells);
                                target.actorCells = std::move(actorCells);
                                target.doors = std::move(doors);
                                target.regions = std::move(regions);
                                target.cellToRegion = std::move(cellToRegion);
                                target.processing = std::move(processing);
                            }
                        } guard{ *dyn, dyn->names, dyn->wireCells, dyn->actorCells, dyn->doors,
                            dyn->regions, dyn->cellToRegion, dyn->processing };

                        dyn->names = std::move(stagedNames);
                        dyn->wireCells = std::move(stagedWire);
                        dyn->actorCells = std::move(stagedActorCells);
                        dyn->doors = std::move(stagedDoors);
                        dyn->regions = std::move(stagedRegions);
                        dyn->cellToRegion = std::move(stagedCellToRegion);
                        dyn->processing = std::move(stagedProcessing);

                        std::erase_if(demand.activeCells, [&](ESM::RefId c) { return evictEngineSet.contains(c); });
                        std::vector<std::span<const char>> witnessSpans;
                        witnessSpans.reserve(survivingActorImages.size());
                        for (const auto& img : survivingActorImages)
                            if (!img.empty()) witnessSpans.push_back(img);
                        demand = InteriorActorScene::savedWitnessDemand({}, demand.activeCells, dyn->names, dyn->actorCells, witnessSpans);

                        std::vector<DynamicActorBody> bodies;
                        for (const auto& b : dynamicActors.bodies) bodies.push_back(b.collision);
                        auto fresh = createScene(bodies, demand);
                        fresh->replaceWorld(world);

                        if (!survivingActorImages.empty())
                        {
                            constexpr uint64_t SceneNeighborMagic = 0x31524f424847494eull;
                            auto joined = survivingActorImages.back();
                            for (size_t i = survivingActorImages.size() - 1; i-- > 0; )
                            {
                                const auto& head = survivingActorImages[i];
                                std::vector<char> next;
                                next.reserve(24 + head.size() + joined.size());
                                const auto putW = [&](uint64_t w) {
                                    for (unsigned b = 0; b < 8; ++b) next.push_back(static_cast<char>((w >> (8 * b)) & 0xffu));
                                };
                                putW(SceneNeighborMagic);
                                putW(head.size());
                                putW(joined.size());
                                next.insert(next.end(), head.begin(), head.end());
                                next.insert(next.end(), joined.begin(), joined.end());
                                joined = std::move(next);
                            }
                            auto prep = fresh->prepareRestore(joined, activeDoors);
                            fresh->install(*prep);
                        }
                        scene->copyPlayersTo(loadout, *fresh);

                        // Move surviving PlacementScene slots cleanly after fresh scene succeeds.
                        size_t dstIdx = 0;
                        for (size_t srcIdx = 0; srcIdx < guard.wireCells.size(); ++srcIdx)
                        {
                            if (evictWireSet.contains(guard.wireCells[srcIdx])) continue;
                            if (srcIdx < dyn->scenes.size()) stagedScenes[dstIdx] = std::move(dyn->scenes[srcIdx]);
                            ++dstIdx;
                        }
                        dyn->scenes = std::move(stagedScenes);
                        dyn->fingerprints = std::move(stagedFingerprints);
                        dyn->placementAvailable = std::move(stagedPlacementAvailable);
                        dyn->activeAreaFlags = std::move(stagedActiveAreaFlags);

                        // Remove evicted placements from story discovery caches so revisiting re-discovers cleanly.
                        std::erase_if(dyn->allBoundNpcs, [&](const BoundNpcPlacement& p) { return evictEngineSet.contains(p.cell); });
                        std::erase_if(dyn->allBoundContainers, [&](const BoundContainerPlacement& p) { return evictEngineSet.contains(p.cell); });
                        std::erase_if(dyn->allBoundActivators, [&](const BoundActivatorPlacement& p) { return evictEngineSet.contains(p.cell); });
                        for (auto it = dyn->allContainerBindings.begin(); it != dyn->allContainerBindings.end(); )
                            it = evictWireSet.contains(it->second.mCell) ? dyn->allContainerBindings.erase(it) : std::next(it);
                        for (auto it = dyn->allActivatorBindings.begin(); it != dyn->allActivatorBindings.end(); )
                            it = evictWireSet.contains(it->second.mCell) ? dyn->allActivatorBindings.erase(it) : std::next(it);

                        if (!scene->loaded()) fresh->unload();
                        *liveDemand = std::move(demand);
                        guard.committed = true;
                        return fresh;
                    };
                }

                placement << scene->fingerprint();
                start.binding.mNavigatingActor = std::move(scene);
            }

            AdmittedContentStories discoveredStories;
            std::vector<uint64_t> explicitReservedStories;
            for (const auto& entry : start.personalScripts) explicitReservedStories.push_back(entry.story);
            for (const auto& container : start.binding.mContainers)
                if (loadout.store().get<ESM::NPC>().search(container.mBase))
                    dyn->allBoundNpcs.push_back({container.mId.value(), container.mBase,
                        start.binding.mEngineCells.at(container.mCell), isInitialCorpseRecord(container.mBase)});
            if (start.autoStories)
            {
                discoveredStories = discoverAdmittedStories(
                    loadout.store(), loadout.contentFingerprint(), dyn->allBoundNpcs, allBoundContainers,
                    start.sharedScript, crypto,
                    [&loadout](ESM::RefId cell, uint64_t refId) {
                        try { loadout.validateDisableEncounter(cell, refId); return true; }
                        catch (const std::exception&) { return false; }
                    },
                    AdmittedContentStories::AutoStoryIdBase, explicitReservedStories, allBoundActivators,
                    true);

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
                    // Bind local Lua objects strictly to the deterministic spawn neighborhood
                    // so NativeLuaRuntime identity stays invariant across exploration and restarts on TS3WLD01.
                    if (!spawnWireCells.contains(container.mCell)) continue;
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
                    if (start.binding.mLuaRuntime->localObjectCount() > 0)
                        for (const auto& container : start.binding.mContainers)
                            if (spawnWireCells.contains(container.mCell))
                                start.binding.mPinnedLuaCells.insert(container.mCell);
                    placement << "\nserver-lua:";
                    static constexpr char hex[] = "0123456789abcdef";
                    for (auto b : start.binding.mLuaRuntime->identity().bytes)
                    {
                        const unsigned v = std::to_integer<unsigned>(b);
                        placement << hex[v >> 4] << hex[v & 0xfu];
                    }
                }
            }

            start.binding.mContent = start.binding.mPolicyContentHash;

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
                    dyn->storyTemplates.push_back(definition);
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

                    dyn->storyTemplates.push_back(definition);
                    for (auto player : start.binding.mPlayers)
                    { definition.character = player.value(); definitions.push_back(definition); }
                }
            }

            const auto appendStockDialogueForBases = [&loadout, dyn](std::span<const ESM::RefId> candidateBases,
                std::vector<ESM::Dialogue>& dialogues) -> bool {
                std::vector<std::unique_ptr<MWWorld::ManualRef>> newSpeakers;
                for (const auto& base : candidateBases)
                {
                    if (!loadout.store().get<ESM::NPC>().search(base)) continue;
                    if (!dyn->scannedDialogueNpcs.insert(base).second) continue;
                    newSpeakers.push_back(std::make_unique<MWWorld::ManualRef>(loadout.store(), base));
                }
                if (newSpeakers.empty()) return false;

                size_t infos = 0, bytes = 0;
                std::map<std::pair<int, ESM::RefId>, size_t> existingByKey;
                std::map<size_t, std::set<ESM::RefId>> existingInfoIds;
                for (size_t idx = 0; idx < dialogues.size(); ++idx)
                {
                    const auto& d = dialogues[idx];
                    existingByKey.emplace(std::pair{ d.mType, d.mId }, idx);
                    auto& ids = existingInfoIds[idx];
                    for (const auto& info : d.mInfo)
                    {
                        ids.insert(info.mId);
                        ++infos;
                        bytes += info.mResponse.size() + info.mResultScript.size();
                    }
                }

                bool changed = false;
                std::set<ESM::RefId> referencedJournals;
                for (const auto& record : loadout.store().get<ESM::Dialogue>())
                {
                    if (record.mType != ESM::Dialogue::Topic && record.mType != ESM::Dialogue::Greeting) continue;
                    const auto key = std::pair{ record.mType, record.mId };
                    const auto foundExisting = existingByKey.find(key);
                    const auto* existingIds = foundExisting != existingByKey.end() ? &existingInfoIds[foundExisting->second] : nullptr;
                    std::list<ESM::DialInfo> newlyMatched;
                    for (const auto& info : record.mInfo)
                    {
                        if (existingIds && existingIds->contains(info.mId)) continue;
                        if (std::ranges::none_of(newSpeakers, [&](const auto& speaker) {
                                return MWDialogue::Filter::matchesActor(speaker->getPtr(), info);
                            })) continue;
                        ++infos;
                        bytes += info.mResponse.size() + info.mResultScript.size();
                        const size_t currentSize = foundExisting != existingByKey.end()
                            ? dialogues[foundExisting->second].mInfo.size() + newlyMatched.size()
                            : newlyMatched.size();
                        if (currentSize == MWScript::DialogueState::MaximumCatalogueInfos
                            || infos > 131072 || bytes > 64 * 1024 * 1024)
                            throw std::invalid_argument("Town dialogue content catalogue exceeds INFO/byte bounds");
                        for (const auto& sel : info.mSelects)
                            if (sel.mFunction == ESM::DialogueCondition::Function_Journal && !sel.mVariable.empty())
                                referencedJournals.insert(ESM::RefId::stringRefId(sel.mVariable));
                        newlyMatched.push_back(info);
                    }
                    if (newlyMatched.empty()) continue;
                    changed = true;
                    if (foundExisting != existingByKey.end())
                    {
                        auto& target = dialogues[foundExisting->second];
                        auto& ids = existingInfoIds[foundExisting->second];
                        for (auto& info : newlyMatched)
                        {
                            ids.insert(info.mId);
                            target.mInfo.push_back(std::move(info));
                        }
                    }
                    else
                    {
                        if (dialogues.size() == MWScript::DialogueState::MaximumCatalogueRecords)
                            throw std::invalid_argument("Town dialogue content catalogue exceeds record bounds");
                        ESM::Dialogue admitted;
                        admitted.blank();
                        admitted.mId = record.mId; admitted.mStringId = record.mStringId; admitted.mType = record.mType;
                        admitted.mInfo = std::move(newlyMatched);
                        const size_t idx = dialogues.size();
                        existingByKey.emplace(key, idx);
                        auto& ids = existingInfoIds[idx];
                        for (const auto& info : admitted.mInfo) ids.insert(info.mId);
                        dialogues.push_back(std::move(admitted));
                    }
                }
                for (const auto& record : loadout.store().get<ESM::Dialogue>())
                {
                    if (record.mType != ESM::Dialogue::Journal || !referencedJournals.contains(record.mId)) continue;
                    const auto key = std::pair{ record.mType, record.mId };
                    if (existingByKey.contains(key)) continue;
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
                    if (dialogues.size() == MWScript::DialogueState::MaximumCatalogueRecords)
                        throw std::invalid_argument("Town dialogue content catalogue exceeds record bounds");
                    changed = true;
                    existingByKey.emplace(key, dialogues.size());
                    dialogues.push_back(std::move(admitted));
                }
                return changed;
            };

            std::shared_ptr<const SharedWorldScript> stockBankScript;
            if (start.binding.mAuthoredAi)
            {
                ESM::Script bank;
                bank.blank();
                bank.mId = ESM::RefId::stringRefId("tes3mp_town_dialogue");
                if (loadout.store().get<ESM::Script>().search(bank.mId))
                    throw std::invalid_argument("Town dialogue bank conflicts with content");
                bank.mScriptText = "begin tes3mp_town_dialogue\nend\n";
                const std::array bankRecords{bank};
                stockBankScript = std::make_shared<const SharedWorldScript>(bank, std::vector<ESM::Global>{},
                    loadout.contentFingerprint(), crypto, bankRecords);
                PersonalScripts::Definition definition{0, StockDialogueStory, stockBankScript};
                definition.running = false;
                definition.stockDialogue = true;
                std::vector<ESM::RefId> initialSpeakerBases;
                for (const auto& owner : start.binding.mContainers)
                    if (loadout.store().get<ESM::NPC>().search(owner.mBase))
                        initialSpeakerBases.push_back(owner.mBase);
                if (restoredSparse)
                    for (const auto& savedStory : restoredSparse->personalStories)
                        for (const auto& base : savedStory.speakerBases)
                            initialSpeakerBases.push_back(base);
                (void)appendStockDialogueForBases(initialSpeakerBases, definition.dialogues);
                dyn->storyTemplates.push_back(definition);
                for (auto player : start.binding.mPlayers)
                { definition.character = player.value(); definitions.push_back(definition); }
            }

            {
                uint64_t campaign = 0;
                for (size_t i = 0; i < 8; ++i) campaign |= uint64_t(start.binding.mContent[i]) << (8 * i);
                dyn->personalCampaignId = campaign;
            }
            if (!definitions.empty())
            {
                if (restoredSparse && !restoredSparse->personalStories.empty())
                {
                    // Preserve original definition order so physicalScope == index + 2 and party.sharedScope match exactly.
                    std::map<std::pair<uint64_t, uint64_t>, size_t> savedOrder;
                    for (size_t idx = 0; idx < restoredSparse->personalStories.size(); ++idx)
                        savedOrder.emplace(std::pair{ restoredSparse->personalStories[idx].character,
                            restoredSparse->personalStories[idx].story }, idx);
                    std::stable_sort(definitions.begin(), definitions.end(),
                        [&](const PersonalScripts::Definition& a, const PersonalScripts::Definition& b) {
                            const auto ia = savedOrder.find({ a.character, a.story });
                            const auto ib = savedOrder.find({ b.character, b.story });
                            const size_t oa = ia != savedOrder.end() ? ia->second : SIZE_MAX;
                            const size_t ob = ib != savedOrder.end() ? ib->second : SIZE_MAX;
                            return oa < ob;
                        });
                }
                start.binding.mPersonalScripts = std::make_shared<const PersonalScripts>(
                    dyn->personalCampaignId, std::move(definitions), crypto);
            }

            std::shared_ptr<CredentialCrypto> runtimeCrypto;
            if (start.autoStories || start.binding.mAuthoredAi || start.binding.mDynamicPlayers)
            {
                runtimeCrypto = makeProductionCredentialCrypto();
                if (!runtimeCrypto) throw std::runtime_error("Dynamic story crypto unavailable");
            }
            if (start.binding.mDynamicPlayers && dyn->defaultPlayerCasts && dyn->defaultPlayerHits)
            {
                start.binding.mEnrollPlayerResources = [scene = start.binding.mNavigatingActor, runtimeCrypto, dyn](
                    PlayerId player, ESM::RefId actorBase,
                    const std::shared_ptr<const PersonalScripts>& current) -> InventoryServiceBinding::PlayerEnrollmentResources {
                    InventoryServiceBinding::PlayerEnrollmentResources out;
                    out.casts = *dyn->defaultPlayerCasts;
                    out.hits = *dyn->defaultPlayerHits;
                    out.melee = [scene, actor = actorBase,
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
                    if (current)
                    {
                        std::vector<PersonalScripts::Definition> updatedDefs = current->definitions();
                        std::set<uint64_t> seenStories;
                        for (const auto& existing : current->definitions())
                        {
                            if (!seenStories.insert(existing.story).second)
                                continue;
                            auto copy = existing;
                            copy.character = player.value();
                            updatedDefs.push_back(std::move(copy));
                        }
                        if (!updatedDefs.empty())
                            out.personalScripts = std::make_shared<const PersonalScripts>(
                                dyn->personalCampaignId, std::move(updatedDefs), *runtimeCrypto);
                    }
                    else if (!dyn->storyTemplates.empty())
                    {
                        std::vector<PersonalScripts::Definition> updatedDefs;
                        updatedDefs.reserve(dyn->storyTemplates.size());
                        for (const auto& tmpl : dyn->storyTemplates)
                        {
                            auto copy = tmpl;
                            copy.character = player.value();
                            updatedDefs.push_back(std::move(copy));
                        }
                        out.personalScripts = std::make_shared<const PersonalScripts>(
                            dyn->personalCampaignId, std::move(updatedDefs), *runtimeCrypto);
                    }
                    return out;
                };
            }

            if (start.autoStories || start.binding.mAuthoredAi)
            {
                start.binding.mExtendPersonalScripts = [&loadout, runtimeCrypto, dyn,
                    autoStories = start.autoStories, authoredAi = start.binding.mAuthoredAi,
                    sharedScript = start.sharedScript, explicitReservedStories, isInitialCorpseRecord,
                    stockBankScript, appendStockDialogueForBases](
                    std::span<const InventoryServiceBinding::DiscoveredCell> discovered,
                    const std::shared_ptr<const PersonalScripts>& current,
                    std::span<const InventoryServiceBinding::QuestItemSource> existingQuestSources,
                    std::span<const InventoryContainerBinding> existingScriptedActivations,
                    std::span<const InventoryContainerBinding> existingScriptedActivators,
                    std::span<const PlayerId> players)
                    -> std::optional<InventoryServiceBinding::StoriesCellAddition> {
                    std::vector<ESM::RefId> newSpeakerBases;
                    bool hasNewStoryCandidate = false;
                    for (const auto& cell : discovered)
                    {
                        for (const auto& cont : cell.containers)
                        {
                            if (const auto* npc = loadout.store().get<ESM::NPC>().search(cont.mBase))
                            {
                                const bool alreadyNpc = std::ranges::any_of(dyn->allBoundNpcs,
                                    [&](const auto& existing) { return existing.placement == cont.mId.value(); });
                                if (!alreadyNpc)
                                {
                                    dyn->allBoundNpcs.push_back({ cont.mId.value(), cont.mBase, cell.engineCell,
                                        isInitialCorpseRecord(cont.mBase) });
                                    if (!npc->mScript.empty() && npc->mScript != sharedScript)
                                        hasNewStoryCandidate = true;
                                }
                                newSpeakerBases.push_back(cont.mBase);
                            }
                        }
                        for (const auto& cont : cell.allContainers)
                        {
                            if (!dyn->allContainerBindings.contains(cont.mId.value()))
                            {
                                const auto* placed = cont.mPlacement ? &*cont.mPlacement : nullptr;
                                const auto* esmCont = loadout.store().get<ESM::Container>().search(cont.mBase);
                                bool leveled = false;
                                if (esmCont)
                                {
                                    if (!esmCont->mScript.empty() && esmCont->mScript != sharedScript)
                                        hasNewStoryCandidate = true;
                                    if (!esmCont->mInventory.mList.empty())
                                        hasNewStoryCandidate = true;
                                    for (const auto& item : esmCont->mInventory.mList)
                                        if (loadout.store().get<ESM::ItemLevList>().search(item.mItem)) { leveled = true; break; }
                                }
                                dyn->allBoundContainers.push_back({ cont.mId.value(), cont.mBase, cell.engineCell,
                                    placed && placed->mIsLocked, placed && !placed->mTrap.empty(),
                                    placed && !placed->mKey.empty(), leveled });
                                dyn->allContainerBindings.emplace(cont.mId.value(), cont);
                            }
                        }
                        for (const auto& act : cell.activators)
                        {
                            if (!dyn->allActivatorBindings.contains(act.mId.value()))
                            {
                                if (const auto* esmAct = loadout.store().get<ESM::Activator>().search(act.mBase))
                                    if (!esmAct->mScript.empty() && esmAct->mScript != sharedScript)
                                        hasNewStoryCandidate = true;
                                dyn->allBoundActivators.push_back({ act.mId.value(), act.mBase, cell.engineCell });
                                dyn->allActivatorBindings.emplace(act.mId.value(), act);
                            }
                        }
                    }

                    std::vector<PersonalScripts::Definition> updatedDefs = current
                        ? current->definitions() : std::vector<PersonalScripts::Definition>{};
                    std::set<uint64_t> existingStoryIds;
                    for (const auto& d : updatedDefs) existingStoryIds.insert(d.story);

                    InventoryServiceBinding::StoriesCellAddition addition;
                    bool scriptsChanged = false;

                    if (autoStories && hasNewStoryCandidate)
                    {
                        auto freshStories = discoverAdmittedStories(
                            loadout.store(), loadout.contentFingerprint(), dyn->allBoundNpcs, dyn->allBoundContainers,
                            sharedScript, *runtimeCrypto,
                            [&loadout](ESM::RefId cell, uint64_t refId) {
                                try { loadout.validateDisableEncounter(cell, refId); return true; }
                                catch (const std::exception&) { return false; }
                            },
                            AdmittedContentStories::AutoStoryIdBase, explicitReservedStories, dyn->allBoundActivators,
                            true);

                        const auto bindAct = [&](uint64_t placementId) {
                            const bool inExisting = std::ranges::any_of(existingScriptedActivations,
                                [&](const auto& c) { return c.mId.value() == placementId; });
                            const bool inAdded = std::ranges::any_of(addition.newScriptedActivations,
                                [&](const auto& c) { return c.mId.value() == placementId; });
                            if (inExisting || inAdded) return;
                            if (const auto it = dyn->allContainerBindings.find(placementId); it != dyn->allContainerBindings.end())
                            {
                                addition.newScriptedActivations.push_back(it->second);
                                return;
                            }
                            for (const auto& cell : discovered)
                                for (const auto& cont : cell.containers)
                                    if (cont.mId.value() == placementId)
                                    {
                                        addition.newScriptedActivations.push_back(cont);
                                        return;
                                    }
                        };

                        for (const auto& story : freshStories.stories)
                        {
                            if (existingStoryIds.contains(story.story))
                            {
                                // Merge any newly loaded linked-container activations into the existing story definition.
                                if (!story.activations.empty())
                                {
                                    for (const auto& act : story.activations) bindAct(act.reference);
                                    for (auto& def : updatedDefs)
                                    {
                                        if (def.story != story.story) continue;
                                        for (const auto& act : story.activations)
                                        {
                                            const bool hasAct = std::ranges::any_of(def.activations,
                                                [&](const auto& existing) { return existing.reference == act.reference; });
                                            if (!hasAct)
                                            {
                                                def.activations.push_back(act);
                                                scriptsChanged = true;
                                            }
                                        }
                                    }
                                    for (auto& tmpl : dyn->storyTemplates)
                                    {
                                        if (tmpl.story != story.story) continue;
                                        for (const auto& act : story.activations)
                                            if (std::ranges::none_of(tmpl.activations,
                                                    [&](const auto& existing) { return existing.reference == act.reference; }))
                                                tmpl.activations.push_back(act);
                                    }
                                }
                                continue;
                            }
                            existingStoryIds.insert(story.story);
                            if (story.activatorSource)
                            {
                                const bool inExisting = std::ranges::any_of(existingScriptedActivators,
                                    [&](const auto& c) { return c.mId.value() == story.placement; });
                                const bool inAdded = std::ranges::any_of(addition.newScriptedActivators,
                                    [&](const auto& c) { return c.mId.value() == story.placement; });
                                if (!inExisting && !inAdded)
                                    if (const auto it = dyn->allActivatorBindings.find(story.placement); it != dyn->allActivatorBindings.end())
                                        addition.newScriptedActivators.push_back(it->second);
                            }
                            if (story.containerActivation) bindAct(story.placement);
                            for (const auto& act : story.activations) bindAct(act.reference);

                            PersonalScripts::Definition definition{0, story.story, story.primary};
                            definition.members = story.members;
                            definition.running = true;
                            definition.dialogues = story.dialogues;
                            definition.encounter = PersonalScripts::EncounterBinding{story.placement, story.sourceBase, story.sourceCell};
                            definition.containerActivation = story.containerActivation;
                            definition.activatorSource = story.activatorSource;
                            definition.activations = story.activations;
                            definition.initialTopics = story.initialTopics;
                            if (std::ranges::none_of(dyn->storyTemplates,
                                    [&](const auto& existing) { return existing.story == story.story; }))
                                dyn->storyTemplates.push_back(definition);
                            for (auto player : players)
                            {
                                definition.character = player.value();
                                updatedDefs.push_back(definition);
                            }
                            scriptsChanged = true;
                        }
                        for (const auto& route : freshStories.acquisitions)
                        {
                            const bool inExisting = std::ranges::any_of(existingQuestSources,
                                [&](const auto& q) { return q.container == route.container && q.item == route.item; });
                            const bool inAdded = std::ranges::any_of(addition.newQuestItemSources,
                                [&](const auto& q) { return q.container == route.container && q.item == route.item; });
                            if (!inExisting && !inAdded)
                                addition.newQuestItemSources.push_back({ route.story, route.container, route.item, route.count });
                        }
                    }

                    if (authoredAi && !newSpeakerBases.empty() && stockBankScript)
                    {
                        std::vector<ESM::Dialogue> stockDialogues;
                        bool foundStock = false;
                        for (const auto& d : updatedDefs)
                            if (d.stockDialogue) { stockDialogues = d.dialogues; foundStock = true; break; }
                        if (!foundStock)
                            for (const auto& tmpl : dyn->storyTemplates)
                                if (tmpl.stockDialogue) { stockDialogues = tmpl.dialogues; break; }
                        if (appendStockDialogueForBases(newSpeakerBases, stockDialogues))
                        {
                            for (auto& tmpl : dyn->storyTemplates)
                                if (tmpl.stockDialogue) tmpl.dialogues = stockDialogues;
                            if (foundStock)
                            {
                                for (auto& d : updatedDefs)
                                    if (d.stockDialogue) d.dialogues = stockDialogues;
                            }
                            else
                            {
                                PersonalScripts::Definition def{0, StockDialogueStory, stockBankScript};
                                def.running = false;
                                def.stockDialogue = true;
                                def.dialogues = std::move(stockDialogues);
                                if (std::ranges::none_of(dyn->storyTemplates,
                                        [](const auto& existing) { return existing.stockDialogue; }))
                                    dyn->storyTemplates.push_back(def);
                                for (auto player : players)
                                { def.character = player.value(); updatedDefs.push_back(def); }
                            }
                            scriptsChanged = true;
                        }
                    }

                    if (!scriptsChanged && addition.newQuestItemSources.empty()
                        && addition.newScriptedActivations.empty() && addition.newScriptedActivators.empty())
                        return std::nullopt;
                    if (scriptsChanged && !updatedDefs.empty())
                        addition.personalScripts = std::make_shared<const PersonalScripts>(
                            dyn->personalCampaignId, std::move(updatedDefs), *runtimeCrypto);
                    return addition;
                };

                start.binding.mPrunePersonalScripts = [runtimeCrypto, dyn](
                    std::vector<PersonalScripts::Definition> survivingDefs) -> std::shared_ptr<const PersonalScripts> {
                    if (survivingDefs.empty()) return {};
                    return std::make_shared<const PersonalScripts>(
                        dyn->personalCampaignId, std::move(survivingDefs), *runtimeCrypto);
                };
            }

            start.binding.mStaticContainers = start.binding.mContainers.size();
            start.binding.mStaticNeighbors = start.binding.mNeighborMeleeSet.size();
            if (restoredSparse)
            {
                if (restoredSparse->dynamicActorsBytes.empty())
                    throw std::invalid_argument("Restored sparse save missing dynamic actors image");
                auto actors = DynamicActorSet::restore(restoredSparse->dynamicActorsBytes);
                std::vector<DynamicActorBody> bodies;
                for (const auto& body : actors.bodies) bodies.push_back(body.collision);
                if (updateStartupDemand && start.binding.mPersonalScripts && !restoredSparse->personalStories.empty())
                {
                    const auto& defs = start.binding.mPersonalScripts->definitions();
                    std::map<std::pair<uint64_t, uint64_t>, size_t> defIdx;
                    for (size_t i = 0; i < defs.size(); ++i)
                        defIdx.emplace(std::pair{ defs[i].character, defs[i].story }, i);
                    std::vector<PersonalScripts::Instance> restoredInstances;
                    std::vector<std::span<const char>> extraImages;
                    for (const auto& st : restoredSparse->personalStories)
                    {
                        const auto it = defIdx.find({ st.character, st.story });
                        if (it == defIdx.end()) continue;
                        restoredInstances.push_back(
                            start.binding.mPersonalScripts->restoreInstance(st.instanceBytes, it->second));
                    }
                    for (const auto& story : restoredInstances)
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
                if (restoredSparse->players.size() != playerCount)
                    throw std::invalid_argument("Sparse save player count changed");
                for (size_t i = 0; i < playerCount; ++i)
                {
                    const auto& sp = restoredSparse->players[i];
                    if (sp.playerId != start.binding.mPlayers[i].value())
                        throw std::invalid_argument("Sparse save player binding changed");
                    if (sp.characterProfileBytes.empty()) continue;
                    auto profile = decodeNativeCharacterProfile(start.binding.mPlayers[i], sp.characterProfileBytes);
                    auto character = constructNativeCharacter(profile,
                        *loadout.store().get<ESM::NPC>().find(start.binding.mActors[i].mBase), loadout.store());
                    start.binding.mCharacters[i] = std::move(profile);
                    bindCharacterResources(start.binding, i, std::make_shared<const ESM::NPC>(std::move(character.body)));
                    if (!std::ranges::equal(start.binding.mCharacterResources[i], sp.characterResources))
                        throw std::invalid_argument("Character resources changed on sparse recovery");
                }
            }
            return start.binding;
        }

        Impl(Startup start, ContentManifestId manifest, CredentialCrypto& crypto, std::span<const std::byte> restored,
            bool clearBountyOnGuardDeath)
            : loadout(std::move(start.options)),
              environment(std::make_unique<Environment>(loadout, manifest, crypto, start.binding.mLootSeed, true)),
              inventory(loadout.store(), loadout.readers(),
                  (start.binding.mClearBountyOnGuardDeath = clearBountyOnGuardDeath,
                      bind(start, loadout, crypto, dynamicState, restored)),
                  !restored.empty())
        {
            inventory.bindSunDamageScale([this](const CanonicalWorldState& world, ESM::RefId region) {
                return environment->sunDamageScale(world, region);
            });
            if (!restored.empty())
            {
                const auto& bound = inventory.characterBinding();
                std::vector<ESM::RefId> references;
                for (const auto& playerActor : bound.mActors) references.push_back(playerActor.mBase);
                for (const auto& shared : bound.mContainers) references.push_back(shared.mBase);
                for (const auto& [id, record] : MWWorld::inventoryRecords(loadout.store())) references.push_back(record);
                for (const auto& [id, record] : MWWorld::inventorySoulRecords(loadout.store())) references.push_back(record);
                for (const auto& npc : loadout.store().get<ESM::NPC>()) references.push_back(npc.mId);
                for (const auto& crea : loadout.store().get<ESM::Creature>()) references.push_back(crea.mId);
                for (const auto& fac : loadout.store().get<ESM::Faction>()) references.push_back(fac.mId);
                for (const auto& sp : loadout.store().get<ESM::Spell>()) references.push_back(sp.mId);
                for (const auto& domain : bound.mAreas)
                    for (const auto& [identity, ref] : domain.mPlacements)
                        for (auto id : {ref.mRefID, ref.mOwner, ref.mSoul, ref.mFaction, ref.mKey, ref.mTrap})
                            if (!id.empty()) references.push_back(id);
                inventory.recover(restored, references);
            }
        }
    };

    InventoryHost::InventoryHost(const std::filesystem::path& descriptor, const ContentManifest& manifest,
        const PlayerIdentityRegistry& players, CredentialCrypto& crypto, std::span<const std::byte> restored,
        bool clearBountyOnGuardDeath)
        : mImpl(std::make_unique<Impl>(
              startup(descriptor, manifest, players), manifest.id(), crypto, restored, clearBountyOnGuardDeath))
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
            if (const auto* ext = cell.asExterior())
                return ext->worldspace().value() == MWWorld::DefaultExteriorCellSpaceId
                    && ext->gridX() >= -32768 && ext->gridX() <= 32767
                    && ext->gridY() >= -32768 && ext->gridY() <= 32767;
            if (const auto* intr = cell.asInterior())
                return mImpl->dynamicState->interiorSpaces.contains(intr->cellSpace().value());
            return false;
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
