#include "inventory_host.hpp"
#include "inventory_service.hpp"
#include <tes3mp/test_support/test_runner.hpp>
#include "actor_campaign.hpp"
#include "content_admission.hpp"
#include "loadout.hpp"
#include "sparse_world_save.hpp"
#include "canonical_persistence_file.hpp"
#include <tes3mp/server_command_reducer.hpp>
#include <apps/openmw/mwworld/cellspaceid.hpp>
#include <apps/openmw/mwworld/esmstore.hpp>
#include <apps/openmw/mwworld/inventoryrecordid.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/loadacti.hpp>
#include <components/esm3/loadbook.hpp>
#include <components/esm3/loadbsgn.hpp>
#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadclas.hpp>
#include <components/esm3/loadclot.hpp>
#include <components/esm3/loadcont.hpp>
#include <components/esm3/loaddial.hpp>
#include <components/esm3/loadench.hpp>
#include <components/esm3/loadglob.hpp>
#include <components/esm3/loadland.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadregn.hpp>
#include <components/esm3/loadscpt.hpp>
#include <components/esm3/loadskil.hpp>
#include <components/esm3/loadspel.hpp>
#include <tes3mp/player_identity.hpp>
#include <tes3mp/server_authentication.hpp>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>

namespace
{
    using namespace TES3MP;
    using namespace TES3MP::Native;
    template<class T> T id(uint64_t value) { return T::fromValue(value).value(); }
    void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
    std::vector<std::byte> image(const ServerApp::NativeInventoryService& owner)
    { return {owner.inventoryImage().begin(), owner.inventoryImage().end()}; }


    void checkOpenWorldSparsePersistence(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        require(std::filesystem::create_directories(scratch), "Open-world scratch creation failed");
        const auto configArg = config.string();
        const char* loadoutArgs[]{"open-world", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();
        const auto refId = [](std::string_view s) { return ESM::RefId::stringRefId(s); };
        const auto extCell = [](int32_t x, int32_t y) {
            return CellId::exterior(id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), x, y);
        };
        const auto intCell = [&](std::string_view name) {
            const uint64_t spaceId = MWWorld::interiorCellSpaceId(refId(name));
            return CellId::interior(id<CellSpaceId>(spaceId));
        };

        // 1. Open-world ContentManifest: NO static cell list or pre-bound interiors!
        const auto manifest = ContentManifest::createOpenWorld(testContentManifestId(),
            id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto seydaExt = extCell(-2, -9);
        const auto arrilleWire = intCell("Seyda Neen, Arrille's Tradehouse");
        const auto eldafireWire = intCell("Seyda Neen, Terurise Girvayne's House");
        require(manifest.contains(seydaExt) && manifest.contains(extCell(-2, -8))
            && manifest.contains(extCell(-2, -6)) && manifest.contains(arrilleWire)
            && manifest.contains(eldafireWire),
            "Open-world manifest failed to admit Morrowind exterior and derived interior cells");

        const auto writeDescriptor = [&](const std::filesystem::path& path, uint64_t respawnTicks) {
            std::ofstream out(path);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "exterior -2 -9\ndoors auto\ncell exterior:1:-2:-9\nareas auto\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn " << respawnTicks << "\n"
                << "authored_ai 1\nstories auto\nstarting_items 1\n\"iron shortsword\" 1 16\n";
        };
        const auto descriptor = scratch / "native.txt";
        writeDescriptor(descriptor, 27000);

        const auto toTransform = [](CellId cell, float x, float y, float z, float yaw = 0.f) {
            double turns = -double(yaw) / (2.0 * 3.141592653589793);
            turns -= std::floor(turns);
            const auto zero = Turn32::fromValue(0);
            return Transform(cell,
                Position3(std::llround(double(x) * 1024), std::llround(double(y) * 1024), std::llround(double(z) * 1024)),
                Orientation3(zero, zero, Turn32::fromValue(uint32_t(uint64_t(std::llround(turns * 4294967296.0))))));
        };
        const auto spawnTransform = toTransform(seydaExt, -11450.f, -71000.f, 300.f);

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4),
                toTransform(seydaExt, -11450.f + float(i * 48), -71000.f, 300.f),
                LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 20));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifestId}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{});
        auto* nativePtr = &dynamic_cast<InventoryService&>(host->service());

        // Verify boot ONLY admitted the spawn 3x3 exterior ring — neither Arrille's Tradehouse nor Eldafire's House!
        require(nativePtr->admittedCellCount() == 9
            && !nativePtr->hasAdmittedCell(arrilleWire)
            && !nativePtr->hasAdmittedCell(eldafireWire)
            && !nativePtr->hasAdmittedCell(extCell(-2, -7)),
            "Open-world boot unexpectedly pre-admitted interiors or distant exteriors");

        // Complete character creation for both players using open-world characterContent.
        const auto catalog = host->characterContent(manifestId, spawnTransform, spawnTransform);
        require(bool(catalog), "Open-world character catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : store.get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : store.get<ESM::Class>())
            if (auto cid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : store.get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "Open-world character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "OpenExplorerB" : "OpenExplorerA"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Open-world chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Open-world character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));

        CanonicalWorldTimeState time;
        time.daysPassed = 1; time.day = 16; time.month = 7; time.year = 427;
        time.millisecondsSinceMidnight = 12 * 3600 * 1000;
        const auto makeWorld = [&]() {
            return CanonicalWorldState::create(time).value();
        };
        uint64_t tick = 2, cmdSeq = 1;
        const auto syncPos = [&](uint64_t player, Transform tr) {
            entities[player - 1] = CanonicalPlayerEntityState(entities[player - 1].playerId(),
                entities[player - 1].entityId(), entities[player - 1].appearanceId(), tr, LinearVelocity3(0, 0, 0),
                entities[player - 1].entityRevision(), *entities[player - 1].authorityEpoch().next(), id<ServerTick>(tick));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        };
        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {},
            std::span<const ServerCommandProposal> controls = {}) {
            const auto world = makeWorld();
            auto step = host->service().prepareNativeTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(cmd), &world, {}, controls);
            require(bool(step), "Open-world player tick failed to prepare");
            const auto motions = step->playerMotions();
            const auto relocs = step->playerRelocations();
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Open-world player tick failed to commit");
            for (const auto& motion : motions)
            {
                require(!motion.physics.blocked, "Player was blocked by an invisible exterior cell boundary!");
                const size_t idx = motion.player.value() - 1;
                entities[idx] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(
                    entities[idx], id<ServerTick>(tick), motion.root, motion.velocity, motion.mode));
            }
            for (const auto& [pid, dest] : relocs)
            {
                const size_t idx = pid.value() - 1;
                entities[idx] = CanonicalPlayerEntityState(entities[idx].playerId(), entities[idx].entityId(),
                    entities[idx].appearanceId(), dest, LinearVelocity3(0, 0, 0),
                    entities[idx].entityRevision(), *entities[idx].authorityEpoch().next(), id<ServerTick>(tick));
            }
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            ++tick;
        };

        // 2. Slice 2: Seamless exterior border crossing across (-2,-9) -> (-2,-8) -> (-2,-7)!
        // Place Player 1 on open road/terrain just south of the (-2,-9)/(-2,-8) seam (y = -65536) and walk North.
        syncPos(1, toTransform(seydaExt, -11000.f, -65620.f, 400.f, 0.f));
        stepTick();
        bool crossedToNorth = false;
        for (int t = 0; t < 60; ++t)
        {
            const auto* plr = authority.findPlayer(id<PlayerId>(1));
            const uint64_t seq = cmdSeq++;
            PlayerMovementControls ctrl{};
            ctrl.forward = 1024;
            const LocomotionIntent intent(LocomotionMode::Run, plr->transform().orientation().z(), ctrl);
            const std::array controls{ServerCommandProposal(id<SessionId>(1), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                PlayerLocomotionCommandProposal(id<LocomotionInputTick>(tick), id<LocomotionInputSequence>(seq), intent))};
            stepTick({}, controls);
            if (entities[0].transform().cell() == extCell(-2, -8))
            { crossedToNorth = true; break; }
        }
        require(crossedToNorth, "Player 1 failed to cross exterior border (-2,-9) -> (-2,-8) seamlessly");
        // Next tick synchronizes the new 3x3 ring around (-2,-8), automatically admitting (-2,-7)!
        stepTick();
        require(nativePtr->hasAdmittedCell(extCell(-2, -7)) && nativePtr->admittedCellCount() >= 12,
            "Entering (-2,-8) did not dynamically admit its northern 3x3 exterior cells");

        // 3. Slice 2 & 3: Dynamic interior teleport door entry into UNADMITTED "Seyda Neen, Arrille's Tradehouse"
        //    + incremental StockDialogueStory + auto-story admission!
        const auto findDoorTo = [&](ESM::RefId fromCell, ESM::RefId destEngineCell) {
            const auto doors = content.teleportDoors(fromCell, std::span<const ESM::RefId>{}, false);
            for (const auto& d : doors)
                if (d.mDestination == destEngineCell)
                    return d;
            throw std::runtime_error("Expected Morrowind teleport door not found");
        };
        const auto activateTeleportDoor = [&](uint64_t player, CellId fromWire, const Loadout::PlacedDoor& door) {
            const auto& p = door.mRef.mPos.pos;
            syncPos(player, toTransform(fromWire, p[0], p[1], p[2] + 8.f));
            stepTick();
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            InteractiveObjectCommandProposal actProp(id<InteractiveObjectId>(door.mIdentity), fromWire,
                plr->transform().position(), ObjectRevision::initial(), ObjectInteractionKind::Activate, std::nullopt);
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()), actProp);
            auto prepared = host->service().prepareDoorActivation(authority, prop);
            require(bool(prepared) && prepared->playerDestination().has_value(),
                "Dynamic teleport door activation failed to prepare");
            const Transform dest = *prepared->playerDestination();
            stepTick(std::move(prepared));
            entities[player - 1] = CanonicalPlayerEntityState(entities[player - 1].playerId(),
                entities[player - 1].entityId(), entities[player - 1].appearanceId(), dest, LinearVelocity3(0, 0, 0),
                entities[player - 1].entityRevision(), *entities[player - 1].authorityEpoch().next(), id<ServerTick>(tick));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
            stepTick();
            return dest;
        };

        const auto arrilleEngine = refId("Seyda Neen, Arrille's Tradehouse");
        const auto seydaEngine = ESM::RefId::esm3ExteriorCell(-2, -9);
        const auto doorToArrille = findDoorTo(seydaEngine, arrilleEngine);
        const auto enteredArrille = activateTeleportDoor(1, seydaExt, doorToArrille);
        require(enteredArrille.cell() == arrilleWire && nativePtr->hasAdmittedCell(arrilleWire),
            "Activating teleport door did not dynamically admit and enter Arrille's Tradehouse");

        // Talk to Arrille (stock dialogue extended on demand) & Hrisskar Flat-Foot (auto story extended on demand)!
        uint64_t arrilleActorId = 0;
        std::array<float, 3> arrillePos{};
        for (const auto& a : content.placedActors(arrilleEngine))
            if (a.mRef.mRefID == refId("arrille"))
            { arrilleActorId = a.mIdentity; arrillePos = {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}; }
        require(arrilleActorId != 0, "Arrille placement absent");
        {
            syncPos(1, toTransform(arrilleWire, arrillePos[0], arrillePos[1] - 48.f, arrillePos[2] + 4.f));
            stepTick();
            const auto viewsBefore = host->service().projectPersonalDialogue(
                authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            uint64_t stockRev = 0;
            for (const auto& v : viewsBefore) if (v.story == StockDialogueStory) { stockRev = v.revision; break; }
            const auto* plr = authority.findPlayer(id<PlayerId>(1));
            const uint64_t seq = cmdSeq++;
            const auto world = makeWorld();
            ClientDialogueIntent di{id<SessionId>(1), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                DialogueIntent{StockDialogueStory, arrilleActorId, 1, stockRev, std::string(StockDialogueGreeting), -1}};
            ServerCommandProposal prop(id<SessionId>(1), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                DialogueIntentCommandProposal{di});
            std::unique_ptr<PreparedNativeInventory> staged;
            require(host->service().appendDialogueIntent(authority, prop, staged, &world),
                "Stock dialogue greeting with Arrille rejected in dynamically admitted interior");
            auto step = host->service().prepareNativeTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(staged), &world, {}, {});
            require(bool(step), "Arrille greeting tick failed to prepare");
            const auto viewsAfter = host->service().projectPersonalDialogue(
                authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get());
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Arrille greeting tick failed to commit");
            ++tick;
            bool gotArrilleGreeting = false;
            for (const auto& v : viewsAfter)
                if (v.story == StockDialogueStory && !v.response.empty() && v.speaker == arrilleActorId)
                    gotArrilleGreeting = true;
            require(gotArrilleGreeting, "Arrille greeting produced empty response after dynamic admission");
        }
        // Exit Arrille's Tradehouse back to Seyda Neen exterior.
        const auto doorOutArrille = findDoorTo(arrilleEngine, seydaEngine);
        const auto backOutside = activateTeleportDoor(1, arrilleWire, doorOutArrille);
        require(backOutside.cell() == seydaExt, "Exit door from Arrille's Tradehouse did not return to Seyda Neen");

        // 4. Enter a SECOND previously unadmitted interior ("Seyda Neen, Eldafire's House" — no auto story!)
        //    loot a container inside, exit, and walk far north so it becomes DORMANT after restart!
        const auto eldafireEngine = refId("Seyda Neen, Terurise Girvayne's House");
        require(!nativePtr->hasAdmittedCell(eldafireWire), "Eldafire's House should not be admitted yet");
        const auto doorToEldafire = findDoorTo(seydaEngine, eldafireEngine);
        const auto enteredEldafire = activateTeleportDoor(1, seydaExt, doorToEldafire);
        require(enteredEldafire.cell() == eldafireWire && nativePtr->hasAdmittedCell(eldafireWire),
            "Failed to dynamically admit and enter Eldafire's House");

        // Find a non-empty projected container inside Eldafire's House and take 1 item from it!
        ContainerId lootedContainer = id<ContainerId>(1);
        ItemPrototypeId lootedProto = id<ItemPrototypeId>(1);
        ItemStackId lootedStackId = id<ItemStackId>(1);
        uint32_t containerCountBefore = 0;
        uint32_t playerCountBefore = 0;
        std::array<float, 3> containerWorldPos{};
        {
            const auto proj = host->service().projectInventory(
                authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Eldafire inventory projection absent");
            bool foundContainer = false;
            for (const auto& placed : content.placedContainers(eldafireEngine))
            {
                const auto it = std::ranges::find(proj->containers, id<ContainerId>(placed.mIdentity),
                    &ReliableContainerInventoryBaseline::container);
                if (it == proj->containers.end() || it->stacks.empty()) continue;
                lootedContainer = it->container;
                lootedProto = it->stacks.front().prototypeId;
                lootedStackId = it->stacks.front().stackId;
                containerCountBefore = it->stacks.front().count;
                containerWorldPos = {placed.mRef.mPos.pos[0], placed.mRef.mPos.pos[1], placed.mRef.mPos.pos[2]};
                foundContainer = true;
                break;
            }
            require(foundContainer, "No lootable container found in Eldafire's House");
            for (const auto& s : proj->playerInventory.front().stacks)
                if (s.prototypeId == lootedProto) playerCountBefore += s.count;

            syncPos(1, toTransform(eldafireWire, containerWorldPos[0] + 24.f, containerWorldPos[1], containerWorldPos[2] + 8.f));
            stepTick();
            const auto proj2 = host->service().projectInventory(
                authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            const auto contIt = std::ranges::find(proj2->containers, lootedContainer,
                &ReliableContainerInventoryBaseline::container);
            require(contIt != proj2->containers.end(), "Loot container missing after approach");
            const auto* plr = authority.findPlayer(id<PlayerId>(1));
            const uint64_t seq = cmdSeq++;
            InventoryTransactionCommand cmd{
                id<PlayerId>(1), InventoryTransactionKind::TakeFromContainer, lootedContainer,
                lootedProto, lootedStackId, 1, std::nullopt, proj2->playerInventory.front().revision,
                contIt->revision, std::nullopt, plr->transform().position(), std::nullopt};
            ServerCommandProposal prop(id<SessionId>(1), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                InventoryCommandProposal{cmd});
            auto prepared = host->service().prepareInventory(authority, prop);
            require(bool(prepared), "Container loot in dynamically admitted interior failed to prepare");
            stepTick(std::move(prepared));
        }
        const auto playerItemCount = [&](uint64_t player, ItemPrototypeId proto) -> uint32_t {
            const auto proj = host->service().projectInventory(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Inventory projection unavailable");
            uint32_t total = 0;
            for (const auto& s : proj->playerInventory.front().stacks)
                if (s.prototypeId == proto) total += s.count;
            return total;
        };
        const auto containerItemCount = [&](uint64_t player, ContainerId cid, ItemPrototypeId proto) -> uint32_t {
            const auto proj = host->service().projectInventory(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj), "Container projection unavailable");
            const auto it = std::ranges::find(proj->containers, cid, &ReliableContainerInventoryBaseline::container);
            require(it != proj->containers.end(), "Target container absent from projection");
            uint32_t total = 0;
            for (const auto& s : it->stacks) if (s.prototypeId == proto) total += s.count;
            return total;
        };
        require(playerItemCount(1, lootedProto) == playerCountBefore + 1
            && containerItemCount(1, lootedContainer, lootedProto) == containerCountBefore - 1,
            "Looted container state mismatch before restart");

        // Exit Eldafire's House and move Player 1 north to (-2,-6) so Eldafire's House is far away.
        const auto doorOutEldafire = findDoorTo(eldafireEngine, seydaEngine);
        (void)activateTeleportDoor(1, eldafireWire, doorOutEldafire);
        syncPos(1, toTransform(extCell(-2, -6), -12000.f, -45000.f, 450.f));
        stepTick();
        require(nativePtr->hasAdmittedCell(extCell(-2, -6)), "Moving to (-2,-6) did not admit destination cell");

        // 4b. Runtime cold-cell eviction (LIVE during a single server uptime, NO restart!):
        //     Verify unoccupied cold interiors (Arrille + Terurise Girvayne's House) and far exteriors
        //     evict cleanly back into mDormantSavedCells, freeing admitted cells/containers/living NPCs,
        //     and then re-entering live hydrates the exact mutated container state without restart!
        {
            const size_t cellsBeforeEvict = nativePtr->admittedCellCount();
            const size_t contsBeforeEvict = nativePtr->admittedContainerCount();
            const size_t actorsBeforeEvict = nativePtr->admittedLivingActorCount();
            const size_t evictedCount = nativePtr->evictColdCells(0, true);
            require(evictedCount >= 2
                && nativePtr->admittedCellCount() + evictedCount == cellsBeforeEvict
                && nativePtr->admittedContainerCount() < contsBeforeEvict
                && nativePtr->admittedLivingActorCount() < actorsBeforeEvict
                && !nativePtr->hasAdmittedCell(eldafireWire)
                && !nativePtr->hasAdmittedCell(arrilleWire)
                && nativePtr->dormantCellCount() >= evictedCount,
                "Live cold-cell eviction did not unload unoccupied interiors and free runtime actors/containers");

            // Re-enter Terurise Girvayne's House LIVE (no restart!) and verify mutated loot state hydrated!
            const size_t dormantBeforeLiveRevisit = nativePtr->dormantCellCount();
            const auto liveReentered = activateTeleportDoor(1, seydaExt, doorToEldafire);
            require(liveReentered.cell() == eldafireWire
                && nativePtr->hasAdmittedCell(eldafireWire)
                && nativePtr->dormantCellCount() + 1 == dormantBeforeLiveRevisit
                && containerItemCount(1, lootedContainer, lootedProto) == containerCountBefore - 1,
                "Live re-hydration after runtime cold-cell eviction failed or reset container state");
            // Exit back out and move Player 1 north to (-2,-6) AND test automatic policy eviction via synchronizeCells!
            (void)activateTeleportDoor(1, eldafireWire, doorOutEldafire);
            nativePtr->setColdCellEvictionPolicy(10, 10, 0);
            syncPos(1, toTransform(extCell(-2, -6), -12000.f, -45000.f, 450.f));
            stepTick();
            require(nativePtr->dormantCellCount() >= 1 && nativePtr->admittedCellCount() < cellsBeforeEvict,
                "Automatic soft-budget cold-cell eviction did not trigger in synchronizeCells");
            // Restore default policy and re-evict Terurise Girvayne's House if still in warm interior LRU before restart test.
            nativePtr->setColdCellEvictionPolicy(36, 24, 900);
            (void)nativePtr->evictColdCells(0, true);
            require(!nativePtr->hasAdmittedCell(eldafireWire), "Eldafire should be dormant before TS3WLD01 save");
            stepTick();
        }

        // 5. Slice 4 (M6): Capture sparse TS3WLD01 save, persist durably via CanonicalPersistenceFile,
        //    test corruption/truncation/policy-mismatch rejection, restart, verify dormant hydration & replay safety!
        const auto savedBytes = image(host->service());
        require(isSparseWorldSave(savedBytes), "Open-world host did not emit TS3WLD01 sparse world save");
        {
            std::array<std::byte, 32> cfgBytes{};
            cfgBytes.fill(std::byte{0x42});
            const auto persistId = CanonicalPersistenceIdentity::create(
                manifestId, ServerConfigurationId::fromBytes(cfgBytes).value(), {}).value();
            const auto dbPath = scratch / "world.state";
            auto opened = ServerApp::CanonicalPersistenceFile::open(dbPath, persistId);
            require(std::holds_alternative<std::unique_ptr<ServerApp::CanonicalPersistenceFile>>(opened),
                "CanonicalPersistenceFile::open failed");
            auto& file = *std::get<std::unique_ptr<ServerApp::CanonicalPersistenceFile>>(opened);
            NullMetricSink metrics;
            NullStructuredEventSink events;
            Observability observability(metrics, events);
            auto emptyState = std::get<CanonicalServerState>(createCanonicalServerState({}, {}));
            CanonicalCommandReducer reducer(std::move(emptyState), observability, manifest);
            for (size_t pi = 0; pi < entities.size(); ++pi)
            {
                auto joined = reducer.prepareJoin(entities[pi], sessions[pi], id<ServerTick>(tick + pi));
                require(joined && reducer.commit(std::move(*joined)), "Persistence reducer join failed");
            }
            const auto world = makeWorld();
            require(file.commit(reducer.latestPublication(), reducer.canonicalRevision(), {}, &world, savedBytes)
                == CanonicalDurabilityResult::Committed,
                "CanonicalPersistenceFile durable commit of TS3WLD01 failed");
            auto reopened = ServerApp::CanonicalPersistenceFile::open(dbPath, persistId);
            require(std::holds_alternative<std::unique_ptr<ServerApp::CanonicalPersistenceFile>>(reopened),
                "CanonicalPersistenceFile reload failed");
            const auto& reloaded = *std::get<std::unique_ptr<ServerApp::CanonicalPersistenceFile>>(reopened);
            require(reloaded.prefix().latest()
                && std::ranges::equal(reloaded.prefix().latest()->nativeInventory(), savedBytes),
                "Reloaded CanonicalPersistenceFile nativeInventory differs from committed TS3WLD01");
        }

        // Reject truncated, corrupted, and policy-mismatched saves atomically.
        {
            auto truncated = savedBytes;
            truncated.resize(truncated.size() / 2);
            bool threw = false;
            try { InventoryHost bad(descriptor, manifest, *registry, *crypto, truncated); }
            catch (const std::exception&) { threw = true; }
            require(threw, "Truncated TS3WLD01 save was not rejected");
        }
        {
            auto corrupted = savedBytes;
            corrupted[corrupted.size() - 5] ^= std::byte{0xff};
            bool threw = false;
            try { InventoryHost bad(descriptor, manifest, *registry, *crypto, corrupted); }
            catch (const std::exception&) { threw = true; }
            require(threw, "Corrupted TS3WLD01 save was not rejected");
        }
        {
            const auto alteredDesc = scratch / "native-altered-policy.txt";
            writeDescriptor(alteredDesc, 10000);
            bool threw = false;
            try { InventoryHost bad(alteredDesc, manifest, *registry, *crypto, savedBytes); }
            catch (const std::exception&) { threw = true; }
            require(threw, "Policy-mismatched TS3WLD01 save was not rejected");
        }
        {
            // Retired T3AREAS1 static area header must be rejected atomically.
            constexpr uint64_t RetiredT3Areas1 = 0x3153414552413354ull;
            std::vector<std::byte> legacyAreas1(64, std::byte{0});
            for (unsigned i = 0; i < 8; ++i)
                legacyAreas1[i] = std::byte((RetiredT3Areas1 >> (8 * i)) & 0xffu);
            bool threw = false;
            try { InventoryHost bad(descriptor, manifest, *registry, *crypto, legacyAreas1); }
            catch (const std::exception&) { threw = true; }
            require(threw, "Retired T3AREAS1 image was not rejected");
        }

        // Clean server restart from TS3WLD01!
        records[0].savedPlayer = entities[0];
        records[1].savedPlayer = entities[1];
        registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));
        host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, savedBytes);
        nativePtr = &dynamic_cast<InventoryService&>(host->service());

        // Verify Player 1 inventory (zero duplication), stock dialogue state, AND Eldafire's House is DORMANT!
        require(playerItemCount(1, lootedProto) == playerCountBefore + 1,
            "Player 1 looted item count changed or duplicated after TS3WLD01 restart");
        require(!nativePtr->hasAdmittedCell(eldafireWire) && nativePtr->dormantCellCount() >= 1,
            "Unoccupied previously visited interior (Eldafire's House) did not remain dormant on restart");
        {
            const auto viewsAfterRestart = host->service().projectPersonalDialogue(
                authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            bool preservedArrille = false;
            for (const auto& v : viewsAfterRestart)
                if (v.story == StockDialogueStory && v.revision >= 1 && v.speaker == arrilleActorId)
                    preservedArrille = true;
            require(preservedArrille, "Stock dialogue state from dynamically visited interior lost on restart");
        }

        // Advance the live RefNum counter after restart (by admitting a fresh interior with generated loot)
        // before hydrating dormant Eldafire's House so saved.mLastGenerated < live mLastGenerated is exercised!
        {
            const auto freshEngine = refId("Seyda Neen, Foryn Gilnith's Shack");
            const auto freshWire = intCell("Seyda Neen, Foryn Gilnith's Shack");
            const auto doorToFresh = findDoorTo(seydaEngine, freshEngine);
            const auto enteredFresh = activateTeleportDoor(1, seydaExt, doorToFresh);
            require(enteredFresh.cell() == freshWire && nativePtr->hasAdmittedCell(freshWire),
                "Fresh interior admission after restart failed");
            const auto doorOutFresh = findDoorTo(freshEngine, seydaEngine);
            (void)activateTeleportDoor(1, freshWire, doorOutFresh);
        }

        // Revisit Eldafire's House after restart: dormant cell MUST hydrate with the exact looted container!
        const size_t dormantBeforeRevisit = nativePtr->dormantCellCount();
        const auto reenteredEldafire = activateTeleportDoor(1, seydaExt, doorToEldafire);
        require(reenteredEldafire.cell() == eldafireWire
            && nativePtr->hasAdmittedCell(eldafireWire)
            && nativePtr->dormantCellCount() + 1 == dormantBeforeRevisit,
            "Revisiting dormant interior did not hydrate and clear its dormant blob");
        require(containerItemCount(1, lootedContainer, lootedProto) == containerCountBefore - 1,
            "Hydrated dormant interior reset looted container instead of preserving post-loot state!");

        // Duplicate command safety after restart: stale revision container take MUST be rejected cleanly!
        {
            const auto* plr = authority.findPlayer(id<PlayerId>(1));
            const uint64_t seq = cmdSeq++;
                InventoryTransactionCommand staleCmd{
                id<PlayerId>(1), InventoryTransactionKind::TakeFromContainer, lootedContainer,
                lootedProto, lootedStackId, 1, std::nullopt, InventoryRevision::initial(),
                ContainerRevision::initial(), std::nullopt, plr->transform().position(), std::nullopt};
            ServerCommandProposal prop(id<SessionId>(1), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                InventoryCommandProposal{staleCmd});
            auto stalePrepared = host->service().prepareInventory(authority, prop);
            require(!stalePrepared, "Stale duplicate container take was unexpectedly accepted after restart");
            require(playerItemCount(1, lootedProto) == playerCountBefore + 1,
                "Rejected stale command modified player inventory");
        }

        std::cout << "PASS exploration-open-world: open-world manifest + seamless exterior crossing (-2,-9)->(-2,-8)->(-2,-7) "
                  << "+ dynamic interior doors (Arrille + Eldafire) + incremental stock dialogue/stories + TS3WLD01 sparse "
                  << "CanonicalPersistenceFile durability + corruption/policy mismatch rejection + dormant interior hydration + replay safety verified\n";
    }

    void checkOpenWorldEastTransition(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        using Clock = std::chrono::steady_clock;
        const auto msSince = [](Clock::time_point t0) {
            return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        };
        require(std::filesystem::create_directories(scratch), "Open-world-east scratch creation failed");
        const auto configArg = config.string();
        const char* loadoutArgs[]{"open-world-east", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();
        const auto extCell = [](int32_t x, int32_t y) {
            return CellId::exterior(id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), x, y);
        };
        const auto manifest = ContentManifest::createOpenWorld(testContentManifestId(),
            id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto seydaExt = extCell(-2, -9);

        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "exterior -2 -9\ndoors auto\ncell exterior:1:-2:-9\nareas auto\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "authored_ai 1\nstories auto\nstarting_items 1\n\"iron shortsword\" 1 16\n";
        }

        const auto toTransform = [](CellId cell, float x, float y, float z, float yaw = 0.f) {
            double turns = -double(yaw) / (2.0 * 3.141592653589793);
            turns -= std::floor(turns);
            const auto zero = Turn32::fromValue(0);
            return Transform(cell,
                Position3(std::llround(double(x) * 1024), std::llround(double(y) * 1024), std::llround(double(z) * 1024)),
                Orientation3(zero, zero, Turn32::fromValue(uint32_t(uint64_t(std::llround(turns * 4294967296.0))))));
        };
        // Position just west of the (-2,-9)/(-1,-9) seam (x = -8192), facing East (yaw = +pi/2),
        // at open flat ground near the southern road / coast heading East toward Pelagiad.
        const float eastYaw = 1.57079632679f;
        const float startX = -8280.f, startY = -71500.f;
        float groundZ = 300.f;
        if (const auto* land = store.get<ESM::Land>().search(-2, -9))
        {
            const auto data = land->getLandData(ESM::Land::DATA_VHGT);
            if (data)
            {
                const int lx = std::clamp(int((startX - (-2.f * 8192.f)) / 128.f), 0, 64);
                const int ly = std::clamp(int((startY - (-9.f * 8192.f)) / 128.f), 0, 64);
                groundZ = std::max(0.f, data->mHeights[ly * 65 + lx]) + 16.f;
            }
        }
        const auto startTransform = toTransform(seydaExt, startX, startY, groundZ, eastYaw);

        std::vector<CanonicalPlayerEntityState> entities{
            CanonicalPlayerEntityState(id<PlayerId>(1), id<EntityId>(1), id<AppearanceId>(4),
                startTransform, LinearVelocity3(0, 0, 0), EntityRevision::initial(),
                AuthorityEpoch::initial(), ServerTick::initial())
        };
        std::vector<CanonicalSessionProgress> sessions{
            CanonicalSessionProgress(id<SessionId>(1), SessionGeneration::initial(), id<PlayerId>(1), id<EntityId>(1), std::nullopt)
        };
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        CredentialDigest digest; digest.bytes.fill(std::byte(31));
        std::vector<PersistedPlayerIdentity> records{
            {{id<PlayerId>(1), id<EntityId>(1), id<AppearanceId>(4), manifestId}, digest, std::nullopt, CharacterProfile::fresh()}
        };
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));

        const auto tBoot = Clock::now();
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, std::span<const std::byte>{});
        auto* nativePtr = &dynamic_cast<InventoryService&>(host->service());
        std::cout << "[east-repro] boot_ms=" << msSince(tBoot) << std::endl;

        const auto catalog = host->characterContent(manifestId, startTransform, startTransform);
        require(bool(catalog), "Catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : store.get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : store.get<ESM::Class>())
            if (auto cid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : store.get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "Character choices unavailable");
        {
            auto profile = CharacterProfile::fresh();
            for (const auto& choice : std::array<CharacterCreationChoice, 5>{
                     SetCharacterName{"Alice"}, SetCharacterAppearance{race->appearances.front()},
                     SetCharacterClass{CharacterClass{cls->id}}, SetCharacterBirthsign{*sign},
                     CompleteCharacterCreation{}})
                profile = std::get<CharacterProfile>(applyCharacterCreation(profile, *catalog, {profile.revision(), choice}));
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Chargen commit failed");
        }

        CanonicalWorldTimeState time;
        time.daysPassed = 1; time.day = 16; time.month = 7; time.year = 427;
        time.millisecondsSinceMidnight = 12 * 3600 * 1000;
        const auto makeWorld = [&]() {
            return CanonicalWorldState::create(time).value();
        };
        uint64_t tick = 2, cmdSeq = 1;
        const auto stepTick = [&](bool walkEast) {
            const auto* plr = authority.findPlayer(id<PlayerId>(1));
            std::vector<ServerCommandProposal> controls;
            if (walkEast)
            {
                const uint64_t seq = cmdSeq++;
                PlayerMovementControls ctrl{};
                ctrl.forward = 1024;
                const LocomotionIntent intent(LocomotionMode::Run, plr->transform().orientation().z(), ctrl);
                controls.emplace_back(id<SessionId>(1), SessionGeneration::initial(),
                    id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                    EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                    PlayerLocomotionCommandProposal(id<LocomotionInputTick>(tick), id<LocomotionInputSequence>(seq), intent));
            }
            const auto world = makeWorld();
            const auto tPrep = Clock::now();
            auto step = host->service().prepareNativeTick(
                authority, id<ServerTick>(tick), 1.f / 30, {}, &world, {}, controls);
            require(bool(step), "East tick failed to prepare");
            const auto motions = step->playerMotions();
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "East tick failed to commit");
            const double prepMs = msSince(tPrep);
            for (const auto& motion : motions)
            {
                require(!motion.physics.blocked, "Player blocked on exterior crossing!");
                entities[0] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(
                    entities[0], id<ServerTick>(tick), motion.root, motion.velocity, motion.mode));
            }
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            const auto tSync = Clock::now();
            host->service().synchronizeCells(authority);
            const double syncMs = msSince(tSync);
            ++tick;
            return std::pair{prepMs, syncMs};
        };

        // Initial synchronize + let gravity settle on terrain before walking East.
        {
            const auto t0 = Clock::now();
            host->service().synchronizeCells(authority);
            std::cout << "[east-repro] initial_sync_ms=" << msSince(t0) << std::endl;
        }
        for (int s = 0; s < 10; ++s)
        {
            const auto [pMs, sMs] = stepTick(false);
            if (s < 3)
                std::cout << "[east-repro] settle[" << s << "] prep_ms=" << pMs << " sync_ms=" << sMs
                          << " x=" << (double(entities[0].transform().position().x()) / 1024.0) << std::endl;
        }

        // Walk East across (-2,-9) -> (-1,-9) (admitting Pelagiad (0,-8), (0,-9), (0,-10)) and run
        // 150 post-crossing ticks (5 full seconds) so both Seyda Neen and Pelagiad NPCs wander
        // simultaneously without navmesh thrashing or rubberbanding!
        bool crossedIntoMinus1 = false;
        double maxPostCrossTickMs = 0.0;
        double admissionSyncMs = 0.0;
        double xAtCross = 0.0;
        std::vector<double> postTickTimes;
        postTickTimes.reserve(150);
        for (int t = 0; t < 260 && postTickTimes.size() < 150; ++t)
        {
            const auto [pMs, sMs] = stepTick(true);
            const CellId afterCell = entities[0].transform().cell();
            const double xNow = double(entities[0].transform().position().x()) / 1024.0;
            if (!crossedIntoMinus1 && afterCell == extCell(-1, -9))
            {
                crossedIntoMinus1 = true;
                admissionSyncMs = sMs;
                xAtCross = xNow;
                std::cout << "[east-repro] CROSSED into (-1,-9) at step=" << t << " x=" << xNow
                          << " prep_ms=" << pMs << " admission_sync_ms=" << sMs
                          << " admitted_cells=" << nativePtr->admittedCellCount()
                          << " has_pelagiad=" << nativePtr->hasAdmittedCell(extCell(0, -8)) << std::endl;
            }
            else if (crossedIntoMinus1)
            {
                const double totalMs = pMs + sMs;
                postTickTimes.push_back(totalMs);
                maxPostCrossTickMs = std::max(maxPostCrossTickMs, totalMs);
                if (postTickTimes.size() <= 5 || totalMs > 50.0)
                    std::cout << "[east-repro] post[" << postTickTimes.size() << "] x=" << xNow
                              << " prep_ms=" << pMs << " sync_ms=" << sMs << std::endl;
            }
        }
        const double xFinal = double(entities[0].transform().position().x()) / 1024.0;
        std::vector<double> sortedTicks = postTickTimes;
        std::ranges::sort(sortedTicks);
        const double p95Ms = sortedTicks.empty() ? 0.0 : sortedTicks[(sortedTicks.size() * 95) / 100];
        const double medianMs = sortedTicks.empty() ? 0.0 : sortedTicks[sortedTicks.size() / 2];
        std::cout << "[east-repro] SUMMARY crossed=" << crossedIntoMinus1
                  << " xAtCross=" << xAtCross << " xFinal=" << xFinal
                  << " deltaX=" << (xFinal - xAtCross)
                  << " admission_sync_ms=" << admissionSyncMs
                  << " median_post_ms=" << medianMs
                  << " p95_post_ms=" << p95Ms
                  << " max_post_tick_ms=" << maxPostCrossTickMs << std::endl;
        require(crossedIntoMinus1, "Player failed to cross East from (-2,-9) into (-1,-9)");
        require(nativePtr->hasAdmittedCell(extCell(0, -8)) && nativePtr->hasAdmittedCell(extCell(0, -9)),
            "Entering (-1,-9) did not dynamically admit Pelagiad (0,-8) and (0,-9)");
        require(xFinal - xAtCross > 200.0, "Player got stuck / rubberbanded after crossing into (-1,-9)");
        require(admissionSyncMs < 2000.0, "Exterior cell admission exceeded latency bound");
        require(p95Ms < 50.0, "Steady-state exterior ticks after Pelagiad admission are thrashing!");
        std::cout << "PASS exploration-open-world-east\n";
    }

    void checkOpenWorldM6(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        std::filesystem::remove_all(scratch);
        require(std::filesystem::create_directories(scratch / "openmw")
            && std::filesystem::create_directories(scratch / "scripts"),
            "Open-world M6 scratch creation failed");
        std::filesystem::copy_file(config / "openmw.cfg", scratch / "openmw/openmw.cfg");
        {
            std::ofstream cfg(scratch / "openmw/openmw.cfg", std::ios::app);
            cfg << "\ndata=" << std::quoted(scratch.generic_string())
                << "\ncontent=m6_soak.omwscripts\n";
        }
        {
            std::ofstream omw(scratch / "m6_soak.omwscripts");
            omw << "GLOBAL: scripts/m6_global.lua\n"
                << "NPC: scripts/m6_npc_local.lua\n"
                << "PLAYER: scripts/client_only.lua\n";
        }
        {
            std::ofstream lua(scratch / "scripts/m6_global.lua");
            lua << "local storage = require('openmw.storage')\n"
                << "local async = require('openmw.async')\n"
                << "local sec = storage.globalSection('m6_soak')\n"
                << "local ticks = 0\n"
                << "local timerCb = async:registerTimerCallback('m6_timer', function(arg)\n"
                << "    sec:set('timer_fired', arg.bonus)\n"
                << "end)\n"
                << "return {\n"
                << "    engineHandlers = {\n"
                << "        onSave = function() return { ticks = ticks } end,\n"
                << "        onLoad = function(saved) if saved then ticks = saved.ticks end end,\n"
                << "    },\n"
                << "    eventHandlers = {\n"
                << "        onServerTick = function(data)\n"
                << "            if data.tick == 99999 then error('forced m6 lua tick failure') end\n"
                << "            ticks = ticks + 1\n"
                << "            sec:set('ticks', ticks)\n"
                << "            sec:set('activePlayers', data.activePlayers)\n"
                << "            if ticks == 1 then\n"
                << "                async:newSimulationTimer(0.05, timerCb, { bonus = 42 })\n"
                << "            end\n"
                << "            for _, obj in ipairs(data.objects) do\n"
                << "                obj:sendEvent('M6Ping', { tick = data.tick })\n"
                << "            end\n"
                << "        end,\n"
                << "    },\n"
                << "}\n";
        }
        {
            std::ofstream lua(scratch / "scripts/m6_npc_local.lua");
            lua << "local pings = 0\n"
                << "local lastTick = 0\n"
                << "return {\n"
                << "    engineHandlers = {\n"
                << "        onSave = function() return { pings = pings, lastTick = lastTick } end,\n"
                << "        onLoad = function(saved)\n"
                << "            if saved then pings = saved.pings; lastTick = saved.lastTick end\n"
                << "        end,\n"
                << "    },\n"
                << "    eventHandlers = {\n"
                << "        M6Ping = function(data)\n"
                << "            pings = pings + 1\n"
                << "            lastTick = data.tick\n"
                << "        end,\n"
                << "    },\n"
                << "}\n";
        }

        const auto luaConfigDir = scratch / "openmw";
        const auto configArg = luaConfigDir.string();
        const char* loadoutArgs[]{"open-world-m6", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();
        const auto refId = [](std::string_view s) { return ESM::RefId::stringRefId(s); };
        const auto extCell = [](int32_t x, int32_t y) {
            return CellId::exterior(id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), x, y);
        };
        const auto intCell = [&](std::string_view name) {
            return CellId::interior(id<CellSpaceId>(MWWorld::interiorCellSpaceId(refId(name))));
        };

        // Discover genuine stock Morrowind enchanted items (CastOnce scrolls or WhenUsed rings/amulets)
        // for Mark, Recall, Divine Intervention, Almsivi Intervention, and a timed self buff.
        const auto findEnchantedItem = [&](auto predicate) -> std::string {
            auto checkRecord = [&](const ESM::RefId& recId, const ESM::RefId& script, const ESM::RefId& enchId) -> bool {
                if (!script.empty() || enchId.empty()) return false;
                const auto* ench = store.get<ESM::Enchantment>().search(enchId);
                if (!ench) return false;
                if (ench->mData.mType != ESM::Enchantment::CastOnce && ench->mData.mType != ESM::Enchantment::WhenUsed)
                    return false;
                if (ench->mData.mType == ESM::Enchantment::WhenUsed && ench->mData.mCharge < ench->mData.mCost)
                    return false;
                if (ench->mEffects.mList.empty()) return false;
                return predicate(*ench);
            };
            for (const auto& book : store.get<ESM::Book>())
                if (book.mData.mIsScroll && checkRecord(book.mId, book.mScript, book.mEnchant))
                    return std::string(book.mId.getRefIdString());
            for (const auto& clot : store.get<ESM::Clothing>())
                if (checkRecord(clot.mId, clot.mScript, clot.mEnchant))
                    return std::string(clot.mId.getRefIdString());
            return {};
        };
        const auto singleSelfEffect = [](ESM::RefId effectId) {
            return [effectId](const ESM::Enchantment& e) {
                return e.mEffects.mList.size() == 1
                    && e.mEffects.mList.front().mData.mEffectID == effectId
                    && e.mEffects.mList.front().mData.mRange == ESM::RT_Self
                    && e.mEffects.mList.front().mData.mArea == 0;
            };
        };
        const std::string markItem = findEnchantedItem(singleSelfEffect(ESM::MagicEffect::Mark));
        const std::string recallItem = findEnchantedItem(singleSelfEffect(ESM::MagicEffect::Recall));
        const std::string divineItem = findEnchantedItem(singleSelfEffect(ESM::MagicEffect::DivineIntervention));
        const std::string almsiviItem = findEnchantedItem(singleSelfEffect(ESM::MagicEffect::AlmsiviIntervention));
        const std::string buffItem = findEnchantedItem([](const ESM::Enchantment& e) {
            if (e.mEffects.mList.size() != 1) return false;
            const auto& ef = e.mEffects.mList.front().mData;
            return ef.mRange == ESM::RT_Self && ef.mArea == 0 && ef.mDuration >= 15
                && (ef.mEffectID == ESM::MagicEffect::Shield
                    || ef.mEffectID == ESM::MagicEffect::Sanctuary
                    || ef.mEffectID == ESM::MagicEffect::Feather
                    || ef.mEffectID == ESM::MagicEffect::Light
                    || ef.mEffectID == ESM::MagicEffect::Chameleon
                    || ef.mEffectID == ESM::MagicEffect::NightEye);
        });
        require(!markItem.empty() && !recallItem.empty() && !divineItem.empty()
            && !almsiviItem.empty() && !buffItem.empty(),
            "Expected stock Morrowind enchanted travel/buff items absent from loadout");
        const std::string weaponRec = store.get<ESM::Weapon>().search(refId("daedric longsword"))
            ? "daedric longsword" : "iron longsword";

        const auto manifest = ContentManifest::createOpenWorld(testContentManifestId(),
            id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto seydaExt = extCell(-2, -9);
        const auto seydaEngine = ESM::RefId::esm3ExteriorCell(-2, -9);
        const auto arrilleEngine = refId("Seyda Neen, Arrille's Tradehouse");
        const auto arrilleWire = intCell("Seyda Neen, Arrille's Tradehouse");
        const auto eldafireEngine = refId("Seyda Neen, Terurise Girvayne's House");
        const auto eldafireWire = intCell("Seyda Neen, Terurise Girvayne's House");
        const auto forynShackEngine = refId("Seyda Neen, Foryn Gilnith's Shack");
        const auto forynShackWire = intCell("Seyda Neen, Foryn Gilnith's Shack");

        const auto writeDescriptor = [&](const std::filesystem::path& path, const std::filesystem::path& cfgDir,
            uint64_t respawnTicks) {
            std::ofstream out(path);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(cfgDir.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "exterior -2 -9\ndoors auto\ncell exterior:1:-2:-9\nareas auto\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn " << respawnTicks << "\n"
                << "authored_ai 1\nstories auto\nstarting_items 7\n"
                << "\"gold_001\" 350 -1\n"
                << std::quoted(weaponRec) << " 1 16\n"
                << std::quoted(markItem) << " 3 -1\n"
                << std::quoted(recallItem) << " 3 -1\n"
                << std::quoted(divineItem) << " 3 -1\n"
                << std::quoted(almsiviItem) << " 3 -1\n"
                << std::quoted(buffItem) << " 2 -1\n";
        };
        const auto descriptor = scratch / "native.txt";
        writeDescriptor(descriptor, luaConfigDir, 27000);

        struct PlacedSpot { uint64_t identity = 0; CellId cell; std::array<float, 3> pos{}; float yaw = 0.f; };
        const auto findNpcInCell = [&](ESM::RefId engineCell, CellId wire, std::string_view record) -> PlacedSpot {
            for (const auto& a : content.placedActors(engineCell))
                if (a.mRef.mRefID == refId(record))
                    return { a.mIdentity, wire, {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}, a.mRef.mPos.rot[2] };
            throw std::runtime_error("Expected NPC placement absent in cell");
        };
        const auto findContInCell = [&](ESM::RefId engineCell, CellId wire, std::string_view record) -> PlacedSpot {
            for (const auto& c : content.placedContainers(engineCell))
                if (c.mRef.mRefID == refId(record))
                    return { c.mIdentity, wire, {c.mRef.mPos.pos[0], c.mRef.mPos.pos[1], c.mRef.mPos.pos[2]}, 0.f };
            throw std::runtime_error("Expected container placement absent in cell");
        };
        const auto fargothSpot = findNpcInCell(seydaEngine, seydaExt, "fargoth");
        const auto darvameSpot = findNpcInCell(seydaEngine, seydaExt, "darvame hleran");
        const auto nucciusSpot = findNpcInCell(seydaEngine, seydaExt, "vodunius nuccius");
        const auto barrelSpot = findContInCell(seydaEngine, seydaExt, "chargen barrel fatigue");
        const auto arrilleSpot = findNpcInCell(arrilleEngine, arrilleWire, "arrille");
        const auto forynSpot = findNpcInCell(forynShackEngine, forynShackWire, "foryn gilnith");

        const auto toTransform = [](CellId cell, float x, float y, float z, float yaw = 0.f) {
            double turns = -double(yaw) / (2.0 * 3.141592653589793);
            turns -= std::floor(turns);
            const auto zero = Turn32::fromValue(0);
            return Transform(cell,
                Position3(std::llround(double(x) * 1024), std::llround(double(y) * 1024), std::llround(double(z) * 1024)),
                Orientation3(zero, zero, Turn32::fromValue(uint32_t(uint64_t(std::llround(turns * 4294967296.0))))));
        };
        const auto nearSpot = [&](const PlacedSpot& spot, float dx = 40.f, float dy = 0.f, float dz = 8.f) {
            return toTransform(spot.cell, spot.pos[0] + dx, spot.pos[1] + dy, spot.pos[2] + dz);
        };

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4),
                nearSpot(fargothSpot, float(i) * 44.f, 0.f, 8.f), LinearVelocity3(0, 0, 0),
                EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 60));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifestId}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{});
        auto* nativePtr = &dynamic_cast<InventoryService&>(host->service());
        require(nativePtr->admittedCellCount() == 9
            && !nativePtr->hasAdmittedCell(arrilleWire)
            && !nativePtr->hasAdmittedCell(eldafireWire)
            && !nativePtr->hasAdmittedCell(forynShackWire),
            "M6 open-world boot unexpectedly pre-admitted interiors");
        require(host->luaRuntime() != nullptr && host->luaRuntime()->admittedScriptCount() == 2
            && host->luaRuntime()->localObjectCount() >= 1,
            "M6 open-world host failed to admit GLOBAL + NPC Lua scripts");
        const uint64_t luaNpcId = fargothSpot.identity;

        // Complete character creation for both players.
        const auto catalog = host->characterContent(manifestId, nearSpot(fargothSpot), nearSpot(fargothSpot));
        require(bool(catalog), "M6 character catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : store.get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : store.get<ESM::Class>())
            if (Misc::StringUtils::ciEqual(value.mId.getRefIdString(), "warrior"))
                if (auto cid = characterRecordId(value.mId.getRefIdString()))
                    if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        if (!cls)
            for (const auto& value : store.get<ESM::Class>())
                if (auto cid = characterRecordId(value.mId.getRefIdString()))
                    if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : store.get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "M6 character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "M6Bob" : "M6Alice"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "M6 chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "M6 character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));

        // Initialize native Environment (time & regional weather) and track canonical world state.
        require(host->environment() != nullptr, "M6 native environment unavailable");
        CanonicalWorldTimeState initTime;
        initTime.daysPassed = 1; initTime.day = 16; initTime.month = 7; initTime.year = 427;
        initTime.millisecondsSinceMidnight = 12 * 3600 * 1000;
        auto baseWorld = CanonicalWorldState::create(initTime).value();
        auto worldState = host->environment()->advance(host->environment()->initialize(baseWorld), id<ServerTick>(1));
        uint64_t tick = 2, cmdSeq = 1;

        const auto syncPos = [&](uint64_t player, Transform tr) {
            entities[player - 1] = CanonicalPlayerEntityState(entities[player - 1].playerId(),
                entities[player - 1].entityId(), entities[player - 1].appearanceId(), tr, LinearVelocity3(0, 0, 0),
                entities[player - 1].entityRevision(), *entities[player - 1].authorityEpoch().next(), id<ServerTick>(tick));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        };
        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {}, bool expectRollback = false,
            std::optional<uint64_t> overrideTick = std::nullopt) {
            const uint64_t t = overrideTick.value_or(tick);
            const auto nextWorld = overrideTick ? worldState : host->environment()->advance(worldState, id<ServerTick>(t));
            auto step = host->service().prepareNativeTick(
                authority, id<ServerTick>(t), 1.f / 30, std::move(cmd), &nextWorld, {}, {});
            require(bool(step), "M6 player tick failed to prepare");
            const auto motions = step->playerMotions();
            const auto relocs = step->playerRelocations();
            if (expectRollback)
            {
                require(step->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                    == CanonicalDurabilityResult::Rejected, "M6 rollback tick did not reject");
                return;
            }
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "M6 player tick failed to commit");
            worldState = nextWorld;
            for (const auto& motion : motions)
            {
                const size_t idx = motion.player.value() - 1;
                entities[idx] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(
                    entities[idx], id<ServerTick>(t), motion.root, motion.velocity, motion.mode));
            }
            for (const auto& [pid, dest] : relocs)
            {
                const size_t idx = pid.value() - 1;
                entities[idx] = CanonicalPlayerEntityState(entities[idx].playerId(), entities[idx].entityId(),
                    entities[idx].appearanceId(), dest, LinearVelocity3(0, 0, 0),
                    entities[idx].entityRevision(), *entities[idx].authorityEpoch().next(), id<ServerTick>(t));
            }
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
            if (!overrideTick) ++tick;
        };
        const auto findDoorTo = [&](ESM::RefId fromCell, ESM::RefId destEngineCell) {
            for (const auto& d : content.teleportDoors(fromCell, std::span<const ESM::RefId>{}, true))
                if (d.mDestination == destEngineCell) return d;
            throw std::runtime_error("Expected teleport door not found");
        };
        const auto activateTeleportDoor = [&](uint64_t player, CellId fromWire, const Loadout::PlacedDoor& door) {
            const auto& p = door.mRef.mPos.pos;
            syncPos(player, toTransform(fromWire, p[0], p[1], p[2] + 8.f));
            stepTick();
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            InteractiveObjectCommandProposal actProp(id<InteractiveObjectId>(door.mIdentity), fromWire,
                plr->transform().position(), ObjectRevision::initial(), ObjectInteractionKind::Activate, std::nullopt);
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()), actProp);
            auto prepared = host->service().prepareDoorActivation(authority, prop);
            require(bool(prepared) && prepared->playerDestination().has_value(), "M6 teleport door prepare failed");
            const Transform dest = *prepared->playerDestination();
            stepTick(std::move(prepared));
            syncPos(player, dest);
            stepTick();
            return dest;
        };
        const auto invBaseline = [&](uint64_t player) {
            auto proj = host->service().projectInventory(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "M6 inventory projection absent");
            return std::move(*proj);
        };
        const auto playerItemCount = [&](uint64_t player, std::string_view itemRecord) -> uint32_t {
            const auto proto = ItemPrototypeId::fromValue(MWWorld::inventoryRecordId(refId(itemRecord))).value();
            const auto proj = invBaseline(player);
            uint32_t total = 0;
            for (const auto& s : proj.playerInventory.front().stacks)
                if (s.prototypeId == proto) total += s.count;
            return total;
        };
        const auto castSelfEnchanted = [&](uint64_t player, std::string_view itemRecord) {
            const auto proto = ItemPrototypeId::fromValue(MWWorld::inventoryRecordId(refId(itemRecord))).value();
            const auto proj = invBaseline(player);
            const auto stackIt = std::ranges::find(proj.playerInventory.front().stacks, proto, &CanonicalItemStack::prototypeId);
            require(stackIt != proj.playerInventory.front().stacks.end(), "M6 enchanted item absent from inventory");
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientMagicUseCommand cmd{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                MagicUseSourceKind::EnchantedItem, stackIt->stackId.value(), MagicUseTargetKind::Self,
                0, id<ServerTick>(tick), id<CombatRevision>(tick), id<CombatRevision>(tick),
                proj.playerInventory.front().revision};
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                cmd.commandSequence, cmd.commandId, cmd.observedCanonicalRevision,
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                MagicUseCommandProposal(cmd));
            auto prepared = host->service().prepareMagicUse(authority, prop, id<ServerTick>(tick));
            if (!prepared)
            {
                const auto raw = image(host->service());
                const auto diagSp = decodeSparseWorldSave(
                    std::span<const char>(reinterpret_cast<const char*>(raw.data()), raw.size()));
                throw std::runtime_error("M6 self enchanted cast rejected: player=" + std::to_string(player)
                    + " item=" + std::string(itemRecord)
                    + " hasCast=" + std::to_string(diagSp.players[player - 1].cast.has_value())
                    + " hp=" + std::to_string(diagSp.players[player - 1].stats[8][2])
                    + " rev=" + std::to_string(proj.playerInventory.front().revision.value()));
            }
            stepTick(std::move(prepared));
            // Step until cast wind-up releases and completes recovery.
            bool finishedCast = false;
            for (int w = 0; w < 120; ++w)
            {
                stepTick();
                const auto savedNow = image(host->service());
                const auto decoded = decodeSparseWorldSave(
                    std::span<const char>(reinterpret_cast<const char*>(savedNow.data()), savedNow.size()));
                if (!decoded.players[player - 1].cast.has_value())
                { finishedCast = true; break; }
            }
            require(finishedCast, "M6 self enchanted cast did not finish within 120 ticks");
        };
        const auto viewsFor = [&](uint64_t player) {
            return host->service().projectPersonalDialogue(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
        };
        const auto findStoryByTopic = [&](uint64_t player, std::string_view topic) -> uint64_t {
            for (const auto& v : viewsFor(player))
                for (const auto& t : v.topics)
                    if (Misc::StringUtils::ciEqual(t, topic)) return v.story;
            return 0;
        };
        const auto viewStory = [&](uint64_t player, uint64_t story) -> ReliablePersonalDialogue {
            for (const auto& v : viewsFor(player))
                if (v.story == story) return v;
            throw std::runtime_error("M6 expected personal dialogue view absent");
        };
        const auto questStage = [&](uint64_t player, uint64_t story, std::string_view qname) -> int {
            for (const auto& q : viewStory(player, story).quests)
                if (Misc::StringUtils::ciEqual(q.topic, qname)) return q.index;
            return 0;
        };
        const auto liveNpcPos = [&](uint64_t npcId, const PlacedSpot& fallback) -> PlacedSpot {
            const auto& scene = nativePtr->actorCollisionScene();
            if (scene.actorId() == npcId)
                return { npcId, fallback.cell, scene.snapshot().mPosition, scene.snapshot().mYaw };
            for (const auto& nb : scene.neighborSnapshots())
                if (nb.mActor == npcId)
                    return { npcId, fallback.cell, nb.mPosition, nb.mYaw };
            return fallback;
        };
        const auto sendParty = [&](uint64_t caller, PartyIntent intent, bool expectAccept = true) {
            const auto* plr = authority.findPlayer(id<PlayerId>(caller));
            const uint64_t seq = cmdSeq++;
            ClientPartyCommand pc{id<SessionId>(caller), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick), intent};
            ServerCommandProposal prop(id<SessionId>(caller), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                PartyCommandProposal{pc});
            std::unique_ptr<PreparedNativeInventory> staged;
            const bool accepted = host->service().appendPartyCommand(authority, prop, staged);
            require(accepted == expectAccept, expectAccept ? "M6 party command rejected" : "M6 party command unexpectedly accepted");
            if (accepted) stepTick(std::move(staged));
        };
        const auto talk = [&](uint64_t player, uint64_t story, const PlacedSpot& speakerSpot,
            std::string_view topic, int32_t choice = -1, bool expectAccept = true) {
            const auto spot = liveNpcPos(speakerSpot.identity, speakerSpot);
            syncPos(player, nearSpot(spot, 36.f, 0.f, 4.f));
            const auto before = viewStory(player, story);
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientDialogueIntent di{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                DialogueIntent{story, speakerSpot.identity, 1, before.revision, std::string(topic), choice}};
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                DialogueIntentCommandProposal{di});
            std::unique_ptr<PreparedNativeInventory> staged;
            const bool accepted = host->service().appendDialogueIntent(authority, prop, staged, &worldState);
            require(accepted == expectAccept, expectAccept ? "M6 dialogue rejected" : "M6 dialogue unexpectedly accepted");
            if (accepted) stepTick(std::move(staged));
        };
        const auto takeFromContainer = [&](uint64_t player, const PlacedSpot& spot, std::string_view itemRecord, uint32_t count) {
            syncPos(player, nearSpot(spot, 32.f, 0.f, 12.f));
            const auto proj = invBaseline(player);
            const auto proto = ItemPrototypeId::fromValue(MWWorld::inventoryRecordId(refId(itemRecord))).value();
            const auto contIt = std::ranges::find(proj.containers, id<ContainerId>(spot.identity),
                &ReliableContainerInventoryBaseline::container);
            require(contIt != proj.containers.end(), "M6 container absent");
            const auto stackIt = std::ranges::find(contIt->stacks, proto, &CanonicalItemStack::prototypeId);
            require(stackIt != contIt->stacks.end() && stackIt->count >= count, "M6 container item absent");
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            InventoryTransactionCommand cmd{
                id<PlayerId>(player), InventoryTransactionKind::TakeFromContainer, id<ContainerId>(spot.identity),
                proto, stackIt->stackId, count, std::nullopt, proj.playerInventory.front().revision,
                contIt->revision, std::nullopt, plr->transform().position(), std::nullopt};
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                InventoryCommandProposal(cmd));
            auto staged = host->service().prepareInventory(authority, prop);
            require(bool(staged), "M6 TakeFromContainer rejected");
            stepTick(std::move(staged));
        };
        const auto decodeCurrentSparse = [&]() {
            const auto raw = image(host->service());
            require(isSparseWorldSave(raw), "Expected TS3WLD01 sparse world save");
            return decodeSparseWorldSave(std::span<const char>(reinterpret_cast<const char*>(raw.data()), raw.size()));
        };
        const auto personalStateFor = [&](uint64_t player, uint64_t story) -> PersonalScripts::Instance {
            const auto sp = decodeCurrentSparse();
            const auto& defs = nativePtr->characterBinding().mPersonalScripts->definitions();
            for (const auto& entry : sp.personalStories)
            {
                if (entry.character != player || entry.story != story) continue;
                for (size_t i = 0; i < defs.size(); ++i)
                    if (defs[i].character == player && defs[i].story == story)
                        return nativePtr->characterBinding().mPersonalScripts->restoreInstance(entry.instanceBytes, i);
            }
            throw std::runtime_error("M6 personal story absent in TS3WLD01");
        };

        // === 1. Server Lua atomic rollback + deterministic timer & local NPC event delivery ===
        host->service().synchronizeCells(authority);
        {
            const auto beforeRollback = image(host->service());
            stepTick({}, true);
            require(host->luaRuntime()->committedTick() == 0
                && !host->luaRuntime()->inspectGlobalStorageSection("m6_soak", "ticks").has_value()
                && image(host->service()) == beforeRollback,
                "M6 rolled-back tick leaked Lua mutations into open-world host");
            for (int k = 0; k < 3; ++k) stepTick();
            require(host->luaRuntime()->committedTick() == 4
                && host->luaRuntime()->inspectGlobalStorageSection("m6_soak", "ticks") == std::optional<std::string>("3.000000")
                && host->luaRuntime()->inspectGlobalStorageSection("m6_soak", "timer_fired") == std::optional<std::string>("42.000000")
                && host->luaRuntime()->inspectLocalScriptField(luaNpcId, "pings") == std::optional<std::string>("3.000000"),
                "M6 open-world server Lua ticks, timer, or local NPC pings did not commit");
        }

        // === 2. M5 Opt-in Parties on TS3WLD01 (MS_Nuccius complete + MS_FargothRing mid-quest) ===
        const uint64_t ringStory = findStoryByTopic(1, "ring");
        const uint64_t nucciusStory = findStoryByTopic(1, "Vodunius Nuccius");
        require(ringStory >= AdmittedContentStories::AutoStoryIdBase
            && nucciusStory >= AdmittedContentStories::AutoStoryIdBase,
            "M6 open-world stories auto did not admit Seyda Neen stories");
        {
            sendParty(1, {nucciusStory, 701, 1, 1, PartyCommandKind::Enroll, false});
            sendParty(2, {nucciusStory, 701, 1, 2, PartyCommandKind::Enroll, false});
            talk(1, nucciusStory, darvameSpot, "Vodunius Nuccius", -1);
            talk(1, nucciusStory, nucciusSpot, "Vodunius Nuccius", -1);
            talk(1, nucciusStory, nucciusSpot, "Vodunius Nuccius", 1);
            require(questStage(1, nucciusStory, "MS_Nuccius") == 100
                && questStage(2, nucciusStory, "MS_Nuccius") == 100
                && playerItemCount(1, "nuccius_ring") == 1 && playerItemCount(2, "nuccius_ring") == 1
                && playerItemCount(1, "gold_001") == 250 && playerItemCount(2, "gold_001") == 250
                && personalStateFor(1, nucciusStory).rewardReceipts.size() == 1
                && personalStateFor(2, nucciusStory).rewardReceipts.size() == 1,
                "M6 party MS_Nuccius completion or RewardReceipts failed");

            // Active in-progress party 702 on MS_FargothRing (stage 10 -> survives restart -> completes after restart!).
            sendParty(1, {ringStory, 702, 1, 1, PartyCommandKind::Enroll, false});
            sendParty(2, {ringStory, 702, 1, 2, PartyCommandKind::Enroll, false});
            takeFromContainer(1, barrelSpot, "ring_keley", 1);
            takeFromContainer(2, barrelSpot, "ring_keley", 1);
            talk(1, ringStory, fargothSpot, "ring", -1);
            require(questStage(1, ringStory, "MS_FargothRing") == 10
                && questStage(2, ringStory, "MS_FargothRing") == 10,
                "M6 active party 702 did not reach stage 10");
        }

        // === 3. M4 Combat: Dynamic interior melee kill + respawn deadline ===
        uint64_t buffExpiresBeforeRestart = 0;
        uint64_t forynRespawnTick = 0;
        uint64_t forynDeathGen = 0;
        {
            const auto doorToForyn = findDoorTo(seydaEngine, forynShackEngine);
            const auto enteredForyn = activateTeleportDoor(1, seydaExt, doorToForyn);
            require(enteredForyn.cell() == forynShackWire && nativePtr->hasAdmittedCell(forynShackWire),
                "M6 dynamic teleport into Foryn's Shack failed");
            syncPos(1, nearSpot(forynSpot, 44.f, 0.f, 4.f));
            stepTick();
            bool forynKilled = false;
            for (int iter = 0; iter < 400 && !forynKilled; ++iter)
            {
                const auto curSp = decodeCurrentSparse();
                const auto spotNow = liveNpcPos(forynSpot.identity, forynSpot);
                const bool canSwing = (!curSp.players[0].swing || !curSp.players[0].swing->pending())
                    && !curSp.players[0].hitRecoveryTicks;
                std::unique_ptr<PreparedNativeInventory> swing;
                if (canSwing)
                {
                    const auto* plr = authority.findPlayer(id<PlayerId>(1));
                    const uint64_t seq = cmdSeq++;
                    ClientMeleeAttackCommand cmd{id<SessionId>(1), SessionGeneration::initial(),
                        id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                        id<ActorId>(forynSpot.identity), id<ServerTick>(tick),
                        id<CombatRevision>(tick), id<CombatRevision>(tick), MeleeAttackType::Chop, 1.f};
                    ServerCommandProposal prop(id<SessionId>(1), SessionGeneration::initial(),
                        cmd.commandSequence, cmd.commandId, cmd.observedCanonicalRevision,
                        EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                        MeleeAttackCommandProposal(cmd));
                    swing = host->service().prepareMeleeAttack(authority, prop, id<ServerTick>(tick));
                }
                stepTick(std::move(swing));
                const auto afterSp = decodeCurrentSparse();
                const auto cellIt = afterSp.cellBlobs.find(forynShackWire);
                require(cellIt != afterSp.cellBlobs.end(), "Foryn's Shack cell missing from sparse save");
                const auto shackState = decodeSavedCellState(cellIt->second);
                for (const auto& npc : shackState.npcs)
                    if (npc.placementId == forynSpot.identity && npc.life.respawnTick > 0)
                    {
                        forynRespawnTick = npc.life.respawnTick;
                        forynDeathGen = npc.life.generation;
                        require(npc.life.deaths.size() == 1 && npc.stats[8][2] <= 0.f,
                            "M6 Foryn death state invalid");
                        forynKilled = true;
                        break;
                    }
                (void)spotNow;
            }
            require(forynKilled && forynRespawnTick > tick, "M6 Alice failed to defeat Foryn Gilnith");
            for (int settle = 0; settle < 90; ++settle)
            {
                const auto spSettle = decodeCurrentSparse();
                if ((!spSettle.players[0].swing || !spSettle.players[0].swing->pending())
                    && !spSettle.players[0].hitRecoveryTicks)
                    break;
                stepTick();
            }
            const auto doorOutForyn = findDoorTo(forynShackEngine, seydaEngine);
            (void)activateTeleportDoor(1, forynShackWire, doorOutForyn);
        }

        // === 4. Mark inside Arrille's Tradehouse + Container loot in Eldafire + Divine & Almsivi Intervention ===
        Transform aliceMarkTransform = toTransform(arrilleWire, 0.f, 0.f, 0.f);
        ContainerId eldafireLootCont = id<ContainerId>(1);
        ItemPrototypeId eldafireLootProto = id<ItemPrototypeId>(1);
        ItemStackId eldafireLootStack = id<ItemStackId>(1);
        uint32_t eldafireContBefore = 0, bobLootBefore = 0;
        CellId aliceInterventionCell = seydaExt;
        CellId bobInterventionCell = seydaExt;
        {
            // Alice enters Arrille's Tradehouse, speaks to Arrille, casts Mark, and exits.
            const auto doorToArrille = findDoorTo(seydaEngine, arrilleEngine);
            const auto doorOutArrille = findDoorTo(arrilleEngine, seydaEngine);
            (void)activateTeleportDoor(1, seydaExt, doorToArrille);
            talk(1, StockDialogueStory, arrilleSpot, StockDialogueGreeting, -1);
            aliceMarkTransform = authority.findPlayer(id<PlayerId>(1))->transform();
            castSelfEnchanted(1, markItem);
            const auto spAfterMark = decodeCurrentSparse();
            require(spAfterMark.players[0].ai.mark.has_value()
                && spAfterMark.players[0].ai.mark->cell() == arrilleWire,
                "M6 Mark inside dynamically admitted Arrille's Tradehouse did not commit");
            (void)activateTeleportDoor(1, arrilleWire, doorOutArrille);

            // Bob enters Terurise Girvayne's House, loots 1 item, and exits.
            const auto doorToEldafire = findDoorTo(seydaEngine, eldafireEngine);
            const auto doorOutEldafire = findDoorTo(eldafireEngine, seydaEngine);
            (void)activateTeleportDoor(2, seydaExt, doorToEldafire);
            {
                const auto proj = invBaseline(2);
                bool found = false;
                std::array<float, 3> cPos{};
                for (const auto& placed : content.placedContainers(eldafireEngine))
                {
                    const auto it = std::ranges::find(proj.containers, id<ContainerId>(placed.mIdentity),
                        &ReliableContainerInventoryBaseline::container);
                    if (it == proj.containers.end() || it->stacks.empty()) continue;
                    eldafireLootCont = it->container;
                    eldafireLootProto = it->stacks.front().prototypeId;
                    eldafireLootStack = it->stacks.front().stackId;
                    eldafireContBefore = it->stacks.front().count;
                    cPos = {placed.mRef.mPos.pos[0], placed.mRef.mPos.pos[1], placed.mRef.mPos.pos[2]};
                    found = true;
                    break;
                }
                require(found, "M6 no lootable container in Eldafire's House");
                for (const auto& s : proj.playerInventory.front().stacks)
                    if (s.prototypeId == eldafireLootProto) bobLootBefore += s.count;
                syncPos(2, toTransform(eldafireWire, cPos[0] + 24.f, cPos[1], cPos[2] + 8.f));
                stepTick();
                const auto proj2 = invBaseline(2);
                const auto contIt = std::ranges::find(proj2.containers, eldafireLootCont,
                    &ReliableContainerInventoryBaseline::container);
                const auto* plr = authority.findPlayer(id<PlayerId>(2));
                const uint64_t seq = cmdSeq++;
                InventoryTransactionCommand cmd{
                    id<PlayerId>(2), InventoryTransactionKind::TakeFromContainer, eldafireLootCont,
                    eldafireLootProto, eldafireLootStack, 1, std::nullopt, proj2.playerInventory.front().revision,
                    contIt->revision, std::nullopt, plr->transform().position(), std::nullopt};
                ServerCommandProposal prop(id<SessionId>(2), SessionGeneration::initial(),
                    id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                    EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                    InventoryCommandProposal{cmd});
                auto staged = host->service().prepareInventory(authority, prop);
                require(bool(staged), "M6 Eldafire container loot rejected");
                stepTick(std::move(staged));
            }
            (void)activateTeleportDoor(2, eldafireWire, doorOutEldafire);

            // Alice casts Divine Intervention -> dynamically admits distant Fort Pelagiad!
            castSelfEnchanted(1, divineItem);
            aliceInterventionCell = authority.findPlayer(id<PlayerId>(1))->transform().cell();
            require(aliceInterventionCell != seydaExt && !sharesCellNeighborhood(seydaExt, aliceInterventionCell)
                && nativePtr->hasAdmittedCell(aliceInterventionCell),
                "M6 Divine Intervention did not dynamically admit & relocate Alice to distant exterior");

            // Bob casts Almsivi Intervention -> dynamically admits distant Temple exterior,
            // then casts a timed self-buff so an active M4 timed effect persists across TS3WLD01 restart!
            castSelfEnchanted(2, almsiviItem);
            bobInterventionCell = authority.findPlayer(id<PlayerId>(2))->transform().cell();
            require(bobInterventionCell != seydaExt && !sharesCellNeighborhood(seydaExt, bobInterventionCell)
                && nativePtr->hasAdmittedCell(bobInterventionCell),
                "M6 Almsivi Intervention did not dynamically admit & relocate Bob to distant temple exterior");
            castSelfEnchanted(2, buffItem);
            {
                const auto spBuff = decodeCurrentSparse();
                require(!spBuff.players[1].timedEffects.empty(), "M6 Bob self buff did not commit timed effect");
                buffExpiresBeforeRestart = spBuff.players[1].timedEffects.front().expiresTick;
            }

            // Cold-evict unoccupied interiors (Foryn's Shack + Eldafire's House + Arrille's Tradehouse) before save!
            (void)nativePtr->evictColdCells(0, true);
            require(!nativePtr->hasAdmittedCell(forynShackWire)
                && !nativePtr->hasAdmittedCell(eldafireWire),
                "M6 unoccupied mutated interiors did not evict into dormant TS3WLD01 blobs");
            stepTick();
        }

        // === 5. Durable CanonicalPersistenceFile commit (TS3WLD01 + Environment time/weather) + tamper rejections ===
        const auto savedBytes = image(host->service());
        require(isSparseWorldSave(savedBytes), "M6 host did not emit TS3WLD01");
        const auto luaTicksBefore = host->luaRuntime()->inspectGlobalStorageSection("m6_soak", "ticks");
        const auto luaPingsBefore = host->luaRuntime()->inspectLocalScriptField(luaNpcId, "pings");
        const uint64_t luaCommitTickBefore = host->luaRuntime()->committedTick();
        require(luaTicksBefore.has_value() && luaPingsBefore.has_value() && luaCommitTickBefore > 4,
            "M6 Lua counters missing before restart");

        const auto dbPath = scratch / "m6-world.state";
        std::array<std::byte, 32> cfgBytes{};
        cfgBytes.fill(std::byte{0x66});
        const auto persistId = CanonicalPersistenceIdentity::create(
            manifestId, ServerConfigurationId::fromBytes(cfgBytes).value(), {}).value();
        CanonicalWorldState reloadedWorld = worldState;
        std::vector<std::byte> reloadedNativeBytes;
        {
            auto opened = ServerApp::CanonicalPersistenceFile::open(dbPath, persistId);
            require(std::holds_alternative<std::unique_ptr<ServerApp::CanonicalPersistenceFile>>(opened),
                "M6 CanonicalPersistenceFile::open failed");
            auto& file = *std::get<std::unique_ptr<ServerApp::CanonicalPersistenceFile>>(opened);
            NullMetricSink metrics;
            NullStructuredEventSink events;
            Observability observability(metrics, events);
            auto emptyState = std::get<CanonicalServerState>(createCanonicalServerState({}, {}));
            CanonicalCommandReducer reducer(std::move(emptyState), observability, manifest);
            for (size_t pi = 0; pi < entities.size(); ++pi)
            {
                auto joined = reducer.prepareJoin(entities[pi], sessions[pi], id<ServerTick>(tick + pi));
                require(joined && reducer.commit(std::move(*joined)), "M6 persistence reducer join failed");
            }
            require(file.commit(reducer.latestPublication(), reducer.canonicalRevision(), {}, &worldState, savedBytes)
                == CanonicalDurabilityResult::Committed,
                "M6 durable commit failed");
            require(file.flush(), "M6 persistence flush failed");

            auto reopened = ServerApp::CanonicalPersistenceFile::open(dbPath, persistId);
            require(std::holds_alternative<std::unique_ptr<ServerApp::CanonicalPersistenceFile>>(reopened),
                "M6 CanonicalPersistenceFile reload failed");
            const auto& reloaded = *std::get<std::unique_ptr<ServerApp::CanonicalPersistenceFile>>(reopened);
            require(reloaded.prefix().latest() && reloaded.prefix().latest()->world().has_value(),
                "M6 reloaded checkpoint missing world state");
            reloadedWorld = *reloaded.prefix().latest()->world();
            require(reloadedWorld == worldState, "M6 reloaded Environment time/weather differs from committed state");
            reloadedNativeBytes.assign(reloaded.prefix().latest()->nativeInventory().begin(),
                reloaded.prefix().latest()->nativeInventory().end());
            require(std::ranges::equal(reloadedNativeBytes, savedBytes),
                "M6 reloaded TS3WLD01 bytes differ from committed image");
        }

        // Reject truncated, corrupted, policy-mismatched (altered Lua/respawn), and retired T3AREAS1 images!
        {
            auto truncated = savedBytes;
            truncated.resize(truncated.size() / 2);
            bool threw = false;
            try { InventoryHost bad(descriptor, manifest, *registry, *crypto, truncated); }
            catch (const std::exception&) { threw = true; }
            require(threw, "M6 truncated TS3WLD01 was not rejected");
        }
        {
            auto corrupted = savedBytes;
            corrupted[corrupted.size() - 9] ^= std::byte{0x5a};
            bool threw = false;
            try { InventoryHost bad(descriptor, manifest, *registry, *crypto, corrupted); }
            catch (const std::exception&) { threw = true; }
            require(threw, "M6 corrupted TS3WLD01 was not rejected");
        }
        {
            const auto alteredDesc = scratch / "native-m6-altered.txt";
            writeDescriptor(alteredDesc, luaConfigDir, 12000);
            bool threw = false;
            try { InventoryHost bad(alteredDesc, manifest, *registry, *crypto, savedBytes); }
            catch (const std::exception&) { threw = true; }
            require(threw, "M6 policy-mismatched TS3WLD01 was not rejected");
        }
        {
            constexpr uint64_t RetiredT3Areas1 = 0x3153414552413354ull;
            std::vector<std::byte> legacyAreas1(64, std::byte{0});
            for (unsigned i = 0; i < 8; ++i)
                legacyAreas1[i] = std::byte((RetiredT3Areas1 >> (8 * i)) & 0xffu);
            bool threw = false;
            try { InventoryHost bad(descriptor, manifest, *registry, *crypto, legacyAreas1); }
            catch (const std::exception&) { threw = true; }
            require(threw, "M6 retired T3AREAS1 save was not rejected");
        }

        // === 6. Clean Server Restart from reloaded CanonicalPersistenceFile (TS3WLD01 + Environment) ===
        records[0].savedPlayer = entities[0];
        records[1].savedPlayer = entities[1];
        registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));
        host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, reloadedNativeBytes);
        nativePtr = &dynamic_cast<InventoryService&>(host->service());
        worldState = reloadedWorld;
        host->environment()->validate(worldState);
        host->service().synchronizeCells(authority);

        // Verify Server Lua survived restart EVEN THOUGH both players saved far outside the spawn ring!
        require(host->luaRuntime() != nullptr
            && host->luaRuntime()->committedTick() == luaCommitTickBefore
            && host->luaRuntime()->inspectGlobalStorageSection("m6_soak", "ticks") == luaTicksBefore
            && host->luaRuntime()->inspectGlobalStorageSection("m6_soak", "timer_fired") == std::optional<std::string>("42.000000")
            && host->luaRuntime()->inspectLocalScriptField(luaNpcId, "pings") == luaPingsBefore,
            "M6 Server Lua global storage, timer, or spawn local NPC state lost across open-world restart");
        // Verify Lua continues advancing cleanly AND rejects runtime error atomically after restart!
        stepTick();
        require(host->luaRuntime()->committedTick() == tick - 1
            && host->luaRuntime()->inspectGlobalStorageSection("m6_soak", "ticks") != luaTicksBefore,
            "M6 post-restart Server Lua did not continue advancing");
        {
            const auto snapBeforeErr = image(host->service());
            const auto ticksBeforeErr = host->luaRuntime()->inspectGlobalStorageSection("m6_soak", "ticks");
            bool threw = false;
            try { stepTick({}, false, 99999); }
            catch (const std::invalid_argument&) { threw = true; }
            require(threw && host->luaRuntime()->inspectGlobalStorageSection("m6_soak", "ticks") == ticksBeforeErr
                && image(host->service()) == snapBeforeErr,
                "M6 post-restart Lua runtime error was not rolled back atomically");
        }

        // Verify M4 timed effect, M5 parties, RewardReceipts, dormant interiors & Mark survived restart!
        {
            const auto spRestart = decodeCurrentSparse();
            require(!spRestart.players[1].timedEffects.empty()
                && spRestart.players[1].timedEffects.front().expiresTick == buffExpiresBeforeRestart,
                "M6 Bob active timed magic effect lost or altered across restart");
            require(spRestart.players[0].ai.mark.has_value()
                && spRestart.players[0].ai.mark->cell() == arrilleWire
                && spRestart.players[0].ai.mark->position() == aliceMarkTransform.position(),
                "M6 Alice Mark transform lost across restart");
            require(entities[0].transform().cell() == aliceInterventionCell
                && entities[1].transform().cell() == bobInterventionCell,
                "M6 player Intervention locations altered on restart");
            require(!nativePtr->hasAdmittedCell(forynShackWire)
                && !nativePtr->hasAdmittedCell(eldafireWire),
                "M6 dormant interiors unexpectedly pre-admitted on restart");
            require(questStage(1, nucciusStory, "MS_Nuccius") == 100
                && questStage(2, nucciusStory, "MS_Nuccius") == 100
                && playerItemCount(1, "nuccius_ring") == 1 && playerItemCount(2, "nuccius_ring") == 1
                && personalStateFor(1, nucciusStory).rewardReceipts.size() == 1
                && personalStateFor(2, nucciusStory).rewardReceipts.size() == 1,
                "M6 completed party MS_Nuccius rewards or RewardReceipts lost/duplicated on restart");
            const auto aRingView = viewStory(1, ringStory);
            const auto bRingView = viewStory(2, ringStory);
            require(aRingView.encounter && bRingView.encounter
                && aRingView.encounter->partyId == 702 && bRingView.encounter->partyId == 702
                && aRingView.encounter->controller == 1
                && questStage(1, ringStory, "MS_FargothRing") == 10
                && questStage(2, ringStory, "MS_FargothRing") == 10,
                "M6 active party 702 (MS_FargothRing) did not restore cleanly across restart");
        }

        // === 7. Post-restart Recall into DORMANT/UNLOADED Arrille's Tradehouse + Recall into UNLOADED admitted exterior ===
        {
            // Alice casts Recall from Pelagiad -> dynamically hydrates Arrille's Tradehouse & teleports to exact Mark!
            castSelfEnchanted(1, recallItem);
            const auto afterRecall = authority.findPlayer(id<PlayerId>(1))->transform();
            require(afterRecall.cell() == arrilleWire
                && afterRecall.position() == aliceMarkTransform.position()
                && nativePtr->hasAdmittedCell(arrilleWire),
                "M6 post-restart Recall did not hydrate & relocate Alice to Arrille's Tradehouse Mark");

            // Also verify Recall to an ADMITTED-but-GEOMETRY-UNLOADED exterior cell (Pelagiad!):
            // Alice returns to Pelagiad via Divine Intervention, casts Mark in Pelagiad, returns to Seyda Neen
            // (Pelagiad stays admitted in mBinding.mAreas while mActiveGeometry unloads Pelagiad!), then Recalls!
            const auto doorOutArrille = findDoorTo(arrilleEngine, seydaEngine);
            (void)activateTeleportDoor(1, arrilleWire, doorOutArrille);
            castSelfEnchanted(1, divineItem);
            const Transform pelagiadMark = authority.findPlayer(id<PlayerId>(1))->transform();
            require(pelagiadMark.cell() == aliceInterventionCell, "M6 second Divine Intervention mismatch");
            castSelfEnchanted(1, markItem);
            syncPos(1, nearSpot(fargothSpot, 44.f, 0.f, 8.f));
            stepTick();
            require(nativePtr->hasAdmittedCell(aliceInterventionCell),
                "Pelagiad should remain admitted while unloaded before Recall");
            castSelfEnchanted(1, recallItem);
            require(authority.findPlayer(id<PlayerId>(1))->transform().cell() == aliceInterventionCell,
                "M6 Recall to admitted-but-geometry-unloaded Pelagiad cell failed");
        }

        // === 8. Post-restart lazy hydration of Foryn's Shack (dead NPC + respawn deadline) + Eldafire + Party 702 finish + Replay safety ===
        {
            // Re-enter dormant Foryn's Shack: Foryn MUST still be dead with exact respawnTick & 1 death event!
            const auto doorToForyn = findDoorTo(seydaEngine, forynShackEngine);
            (void)activateTeleportDoor(1, seydaExt, doorToForyn);
            const auto spForyn = decodeCurrentSparse();
            const auto shackState = decodeSavedCellState(spForyn.cellBlobs.at(forynShackWire));
            bool verifiedDeadForyn = false;
            for (const auto& npc : shackState.npcs)
                if (npc.placementId == forynSpot.identity)
                {
                    require(npc.life.respawnTick == forynRespawnTick
                        && npc.life.generation == forynDeathGen
                        && npc.life.deaths.size() == 1
                        && npc.stats[8][2] <= 0.f,
                        "M6 hydrated Foryn Gilnith lost death state, respawn deadline, or duplicated death event");
                    verifiedDeadForyn = true;
                }
            require(verifiedDeadForyn, "M6 Foryn Gilnith absent after dormant shack hydration");

            // Re-enter dormant Eldafire's House with Bob: looted container count preserved, stale take rejected!
            const auto doorToEldafire = findDoorTo(seydaEngine, eldafireEngine);
            (void)activateTeleportDoor(2, seydaExt, doorToEldafire);
            {
                const auto proj = invBaseline(2);
                const auto contIt = std::ranges::find(proj.containers, eldafireLootCont,
                    &ReliableContainerInventoryBaseline::container);
                require(contIt != proj.containers.end(), "M6 Eldafire container missing after restart");
                uint32_t contNow = 0, bobNow = 0;
                for (const auto& s : contIt->stacks) if (s.prototypeId == eldafireLootProto) contNow += s.count;
                for (const auto& s : proj.playerInventory.front().stacks) if (s.prototypeId == eldafireLootProto) bobNow += s.count;
                require(contNow == eldafireContBefore - 1 && bobNow == bobLootBefore + 1,
                    "M6 hydrated Eldafire container or Bob inventory mismatched after restart");
                // Stale duplicate container take rejected!
                const auto* plr = authority.findPlayer(id<PlayerId>(2));
                const uint64_t seq = cmdSeq++;
                InventoryTransactionCommand staleCmd{
                    id<PlayerId>(2), InventoryTransactionKind::TakeFromContainer, eldafireLootCont,
                    eldafireLootProto, eldafireLootStack, 1, std::nullopt, InventoryRevision::initial(),
                    ContainerRevision::initial(), std::nullopt, plr->transform().position(), std::nullopt};
                ServerCommandProposal prop(id<SessionId>(2), SessionGeneration::initial(),
                    id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                    EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                    InventoryCommandProposal{staleCmd});
                require(!host->service().prepareInventory(authority, prop),
                    "M6 stale duplicate container take was accepted after restart");
            }

            // Complete active Party 702 (MS_FargothRing) after restart & verify duplicate enroll rejected!
            syncPos(1, nearSpot(fargothSpot, 40.f, 0.f, 8.f));
            syncPos(2, nearSpot(fargothSpot, 80.f, 0.f, 8.f));
            stepTick();
            talk(1, ringStory, fargothSpot, "ring", 2);
            require(questStage(1, ringStory, "MS_FargothRing") == 100 && playerItemCount(1, "ring_keley") == 0
                && questStage(2, ringStory, "MS_FargothRing") == 100 && playerItemCount(2, "ring_keley") == 0,
                "M6 post-restart party 702 completion failed");
            // Duplicate enroll on already-completed party/story rejected without duplicating rewards!
            sendParty(1, {nucciusStory, 701, 1, 1, PartyCommandKind::Enroll, false}, false);
            require(playerItemCount(1, "nuccius_ring") == 1 && playerItemCount(2, "nuccius_ring") == 1,
                "M6 duplicate party enroll altered rewards");
        }

        std::cout << "PASS exploration-open-world-m6: combined M4 combat (timed buff + melee death/respawn) + "
                  << "M5 parties (MS_Nuccius receipts + active MS_FargothRing continuation) + Server Lua (GLOBAL + local NPC "
                  << "storage/timer/rollback/restart) + Mark/Recall/Divine+Almsivi Intervention (unadmitted + dormant + unloaded) + "
                  << "Environment time/weather + TS3WLD01 CanonicalPersistenceFile + tamper/T3AREAS1 rejection verified\n";
    }

    void checkCombatSwings(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        if (std::filesystem::exists(scratch)) std::filesystem::remove_all(scratch);
        require(std::filesystem::create_directories(scratch), "Combat-swings scratch creation failed");
        const auto extCell = [](int32_t x, int32_t y) {
            return CellId::exterior(id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), x, y);
        };
        const auto refId = [](std::string_view text) { return ESM::RefId::stringRefId(text); };

        const auto configArg = config.string();
        const char* loadoutArgs[]{"combat-swings", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();

        const auto findSelfEnchantedItem = [&](auto&& predicate) -> std::string {
            for (const auto& item : store.get<ESM::Book>())
                if (!item.mEnchant.empty() && item.mScript.empty())
                    if (const auto* ench = store.get<ESM::Enchantment>().search(item.mEnchant);
                        ench && ench->mData.mType == ESM::Enchantment::CastOnce && !ench->mEffects.mList.empty()
                        && predicate(*ench))
                        return std::string(item.mId.getRefIdString());
            for (const auto& item : store.get<ESM::Clothing>())
                if (!item.mEnchant.empty() && item.mScript.empty())
                    if (const auto* ench = store.get<ESM::Enchantment>().search(item.mEnchant);
                        ench && ench->mData.mType == ESM::Enchantment::WhenUsed && !ench->mEffects.mList.empty()
                        && predicate(*ench))
                        return std::string(item.mId.getRefIdString());
            return {};
        };
        const std::string boundDaggerItem = findSelfEnchantedItem([](const ESM::Enchantment& e) {
            return std::ranges::any_of(e.mEffects.mList, [](const auto& fx) {
                return fx.mData.mEffectID == ESM::MagicEffect::BoundDagger && fx.mData.mRange == ESM::RT_Self
                    && fx.mData.mDuration >= 10;
            });
        });
        const std::string selfBuffItem = findSelfEnchantedItem([](const ESM::Enchantment& e) {
            const auto& ef = e.mEffects.mList.front().mData;
            return e.mEffects.mList.size() == 1 && ef.mRange == ESM::RT_Self && ef.mArea == 0 && ef.mDuration >= 15
                && (ef.mEffectID == ESM::MagicEffect::Shield || ef.mEffectID == ESM::MagicEffect::Feather
                    || ef.mEffectID == ESM::MagicEffect::Light || ef.mEffectID == ESM::MagicEffect::NightEye);
        });
        require(!selfBuffItem.empty(), "Expected stock self-buff enchanted item absent");
        std::string lockpickItem;
        for (const auto& lp : store.get<ESM::Lockpick>())
            if (!lp.mModel.empty() && lp.mData.mUses > 0)
            { lockpickItem = lp.mId.getRefIdString(); break; }
        require(!lockpickItem.empty(), "Expected stock lockpick absent");

        const auto manifest = ContentManifest::createOpenWorld(testContentManifestId(),
            id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto seydaExt = extCell(-2, -9);
        const auto seydaEngine = ESM::RefId::esm3ExteriorCell(-2, -9);

        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "exterior -2 -9\ndoors auto\ncell exterior:1:-2:-9\nareas auto\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "authored_ai 1\nstarting_items " << (boundDaggerItem.empty() ? 2 : 3) << "\n"
                << std::quoted(selfBuffItem) << " 3 -1\n"
                << std::quoted(lockpickItem) << " 1 -1\n";
            if (!boundDaggerItem.empty())
                out << std::quoted(boundDaggerItem) << " 3 -1\n";
        }

        struct PlacedSpot { uint64_t identity = 0; CellId cell; std::array<float, 3> pos{}; };
        PlacedSpot fargothSpot{0, seydaExt, {}};
        for (const auto& a : content.placedActors(seydaEngine))
            if (a.mRef.mRefID == refId("fargoth"))
            {
                fargothSpot = {a.mIdentity, seydaExt, {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}};
                break;
            }
        require(fargothSpot.identity != 0, "Fargoth placement absent");
        const auto toTransform = [](CellId cell, float x, float y, float z) {
            const auto zero = Turn32::fromValue(0);
            return Transform(cell,
                Position3(std::llround(double(x) * 1024), std::llround(double(y) * 1024), std::llround(double(z) * 1024)),
                Orientation3(zero, zero, zero));
        };

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4),
                toTransform(seydaExt, fargothSpot.pos[0] + float(i) * 60.f, fargothSpot.pos[1] + 200.f, fargothSpot.pos[2] + 8.f),
                LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 80));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifestId}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{});

        const auto catalog = host->characterContent(manifestId, entities[0].transform(), entities[0].transform());
        require(bool(catalog), "Combat-swings catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : store.get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : store.get<ESM::Class>())
            if (Misc::StringUtils::ciEqual(value.mId.getRefIdString(), "sorcerer"))
                if (auto cid = characterRecordId(value.mId.getRefIdString()))
                    if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        if (!cls)
            for (const auto& value : store.get<ESM::Class>())
                if (auto cid = characterRecordId(value.mId.getRefIdString()))
                    if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : store.get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "Combat-swings character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "SwingBob" : "SwingAlice"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Combat-swings chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Combat-swings character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));

        CanonicalWorldTimeState initTime;
        initTime.daysPassed = 1; initTime.day = 16; initTime.month = 7; initTime.year = 427;
        initTime.millisecondsSinceMidnight = 12 * 3600 * 1000;
        auto baseWorld = CanonicalWorldState::create(initTime).value();
        auto worldState = host->environment()->advance(host->environment()->initialize(baseWorld), id<ServerTick>(1));
        uint64_t tick = 2, cmdSeq = 1;
        host->service().synchronizeCells(authority);

        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {},
            std::span<const ServerCommandProposal> controls = {},
            std::vector<ReliableCombatEventBatch>* outEvents = nullptr) {
            const auto nextWorld = host->environment()->advance(worldState, id<ServerTick>(tick));
            auto step = host->service().prepareNativeTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(cmd), &nextWorld, {}, controls);
            require(bool(step), "Combat-swings player tick failed to prepare");
            if (outEvents)
                for (uint64_t viewer : {1, 2})
                    if (auto batch = host->service().projectCombatEvents(
                            authority, id<SessionId>(viewer), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get()))
                        outEvents->push_back(std::move(*batch));
            const auto motions = step->playerMotions();
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Combat-swings player tick failed to commit");
            worldState = nextWorld;
            for (const auto& motion : motions)
            {
                const size_t idx = motion.player.value() - 1;
                entities[idx] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(
                    entities[idx], id<ServerTick>(tick), motion.root, motion.velocity, motion.mode));
            }
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
            ++tick;
        };
        const auto combatView = [&](uint64_t viewer) {
            auto snap = host->service().projectCombat(
                authority, id<SessionId>(viewer), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(snap), "Combat-swings combat snapshot absent");
            return std::move(*snap);
        };
        const auto presentationOf = [](const LatestWinsCombatSnapshot& snap, uint8_t kind, uint64_t idVal)
            -> const ActorPresentationSnapshot& {
            const auto it = std::ranges::find_if(snap.presentation(),
                [&](const auto& p) { return p.kind == kind && p.id == idVal; });
            require(it != snap.presentation().end(), "Expected actor presentation absent");
            return *it;
        };
        const auto makeControl = [&](uint64_t player, uint8_t drawState, uint8_t attackIntent = 0) {
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            PlayerMovementControls ctrl{0, 0, 0, Turn32::fromValue(0), false, drawState, attackIntent};
            LocomotionIntent intent(LocomotionMode::Walk, Turn32::fromValue(0), ctrl);
            return ServerCommandProposal(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                PlayerLocomotionCommandProposal(id<LocomotionInputTick>(seq), id<LocomotionInputSequence>(seq), intent));
        };
        const auto makeSwing = [&](uint64_t player, std::optional<ActorId> target,
            MeleeAttackType dir = MeleeAttackType::Slash, float strength = 0.7f,
            std::optional<PlayerId> targetPlayer = std::nullopt) {
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientMeleeAttackCommand cmd{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                target, id<ServerTick>(tick), id<CombatRevision>(tick), id<CombatRevision>(tick), dir, strength,
                std::nullopt, targetPlayer};
            return ServerCommandProposal(id<SessionId>(player), SessionGeneration::initial(),
                cmd.commandSequence, cmd.commandId, cmd.observedCanonicalRevision,
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                MeleeAttackCommandProposal(cmd));
        };

        // 1. Edge-triggered drawState replication via PlayerMovementControls.
        stepTick();
        for (uint8_t ds : {uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(0)})
        {
            const std::array ctrls{makeControl(1, ds)};
            stepTick({}, ctrls);
            const auto bobSnap = combatView(2);
            require(presentationOf(bobSnap, 1, 1).drawState == ds,
                "Peer did not observe authoritative player drawState change");
        }

        // 2. Explicit invalid or out-of-reach targetActorId must remain rejected.
        require(!host->service().prepareMeleeAttack(authority, makeSwing(1, id<ActorId>(999999999)), id<ServerTick>(tick)),
            "Bogus targetActorId was unexpectedly accepted");
        require(!host->service().prepareMeleeAttack(authority, makeSwing(1, id<ActorId>(fargothSpot.identity)), id<ServerTick>(tick)),
            "Out-of-reach explicit targetActorId was unexpectedly accepted");

        // 3. Untargeted Hand-to-Hand (punching air) replicates to peer and costs fatigue.
        const float aliceFatigueBefore = combatView(1).selfFatigue();
        auto punch = host->service().prepareMeleeAttack(authority, makeSwing(1, std::nullopt, MeleeAttackType::Slash, 0.7f),
            id<ServerTick>(tick));
        require(bool(punch), "Untargeted Hand-to-Hand punch was rejected");
        stepTick(std::move(punch));
        std::set<uint8_t> punchPhases;
        bool sawPunchDrawState = false;
        float minAliceFatigue = aliceFatigueBefore;
        for (int i = 0; i < 60; ++i)
        {
            minAliceFatigue = std::min(minAliceFatigue, combatView(1).selfFatigue());
            const auto bobSnap = combatView(2);
            const auto& alicePose = presentationOf(bobSnap, 1, 1);
            if (alicePose.phase >= 1 && alicePose.phase <= 4)
            {
                require(alicePose.group == "handtohand", "Unarmed punch projected wrong animation group");
                punchPhases.insert(alicePose.phase);
                if (alicePose.phase <= 3) sawPunchDrawState |= (alicePose.drawState == 1);
            }
            if (alicePose.phase == 4) break;
            stepTick();
        }
        require(punchPhases.contains(1) && punchPhases.contains(2) && punchPhases.contains(3) && punchPhases.contains(4)
            && sawPunchDrawState, "Untargeted Hand-to-Hand punch did not replicate all phases and weapon drawState to peer");
        require(minAliceFatigue < aliceFatigueBefore,
            "Untargeted Hand-to-Hand punch did not apply stock attacker fatigue loss");
        stepTick();

        // 4. Concurrent 2-player untargeted swings on the exact same tick + same-player duplicate rejected.
        auto dualSwing = host->service().prepareMeleeAttack(authority, makeSwing(1, std::nullopt, MeleeAttackType::Chop, 0.5f),
            id<ServerTick>(tick));
        require(bool(dualSwing), "Alice concurrent swing rejected");
        require(!host->service().appendMeleeAttack(authority, makeSwing(1, std::nullopt, MeleeAttackType::Thrust, 0.5f),
            id<ServerTick>(tick), *dualSwing), "Same-player duplicate melee attack on same tick was accepted");
        require(host->service().appendMeleeAttack(authority, makeSwing(2, std::nullopt, MeleeAttackType::Thrust, 0.8f),
            id<ServerTick>(tick), *dualSwing), "Second player concurrent melee attack on same tick was rejected");
        stepTick(std::move(dualSwing));
        {
            const auto bobSnap = combatView(2);
            const auto& alicePose = presentationOf(bobSnap, 1, 1);
            const auto& bobPose = presentationOf(bobSnap, 1, 2);
            require(alicePose.phase >= 1 && alicePose.phase <= 3 && alicePose.group == "handtohand"
                && bobPose.phase >= 1 && bobPose.phase <= 3 && bobPose.group == "handtohand",
                "Concurrent two-player swings did not both start on the same tick");
        }

        // 5. Save and restart server mid-untargeted-swing; swing must recover and finish cleanly.
        {
            const auto savedMidSwing = image(host->service());
            host.reset();
            host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, savedMidSwing);
            host->service().synchronizeCells(authority);
            bool bothFinished = false;
            for (int i = 0; i < 90; ++i)
            {
                stepTick();
                const auto sp = decodeSparseWorldSave(std::span<const char>(
                    reinterpret_cast<const char*>(image(host->service()).data()), image(host->service()).size()));
                if ((!sp.players[0].swing || !sp.players[0].swing->pending())
                    && (!sp.players[1].swing || !sp.players[1].swing->pending()))
                { bothFinished = true; break; }
            }
            require(bothFinished, "Mid-untargeted-swing restart did not recover and complete both swings");
        }

        // 6. Cast Bound Dagger -> auto-equip + drawState=1 -> untargeted Bound Dagger swing + concurrent Bob cast!
        const auto makeEnchantCast = [&](uint64_t player, std::string_view itemRecord) {
            auto proj = host->service().projectInventory(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Inventory projection absent");
            const auto proto = ItemPrototypeId::fromValue(MWWorld::inventoryRecordId(refId(itemRecord))).value();
            const auto stackIt = std::ranges::find(proj->playerInventory.front().stacks, proto, &CanonicalItemStack::prototypeId);
            require(stackIt != proj->playerInventory.front().stacks.end(), "Enchanted item absent");
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientMagicUseCommand cmd{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                MagicUseSourceKind::EnchantedItem, stackIt->stackId.value(), MagicUseTargetKind::Self,
                0, id<ServerTick>(tick), id<CombatRevision>(tick), id<CombatRevision>(tick),
                proj->playerInventory.front().revision};
            return ServerCommandProposal(id<SessionId>(player), SessionGeneration::initial(),
                cmd.commandSequence, cmd.commandId, cmd.observedCanonicalRevision,
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                MagicUseCommandProposal(cmd));
        };
        const auto spellHash = [](std::string_view name) {
            uint64_t hash = 14695981039346656037ull;
            for (unsigned char c : name)
            {
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                hash = (hash ^ c) * 1099511628211ull;
            }
            return hash;
        };
        const auto makeSpellCast = [&](uint64_t player, std::string_view spellRecord) {
            auto proj = host->service().projectInventory(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Inventory projection absent");
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientMagicUseCommand cmd{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                MagicUseSourceKind::Spell, spellHash(spellRecord), MagicUseTargetKind::Self,
                0, id<ServerTick>(tick), id<CombatRevision>(tick), id<CombatRevision>(tick),
                proj->playerInventory.front().revision};
            return ServerCommandProposal(id<SessionId>(player), SessionGeneration::initial(),
                cmd.commandSequence, cmd.commandId, cmd.observedCanonicalRevision,
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                MagicUseCommandProposal(cmd));
        };
        // Prefer known "bound dagger" spell (Sorcerer starts with it), falling back to enchanted Bound Dagger item.
        auto castBound = host->service().prepareMagicUse(authority, makeSpellCast(1, "bound dagger"), id<ServerTick>(tick));
        if (!castBound && !boundDaggerItem.empty())
            castBound = host->service().prepareMagicUse(authority, makeEnchantCast(1, boundDaggerItem), id<ServerTick>(tick));
        require(bool(castBound), "Bound Dagger cast was rejected");
        stepTick(std::move(castBound));
        bool sawCastDrawSpell = false;
        bool castFinished = false;
        for (int i = 0; i < 120; ++i)
        {
            const auto bobSnap = combatView(2);
            const auto& alicePose = presentationOf(bobSnap, 1, 1);
            if (alicePose.cast != 0 && alicePose.castPhase >= 3)
                sawCastDrawSpell |= (alicePose.drawState == 2);
            stepTick();
            const auto sp = decodeSparseWorldSave(std::span<const char>(
                reinterpret_cast<const char*>(image(host->service()).data()), image(host->service()).size()));
            if (!sp.players[0].cast.has_value()) { castFinished = true; break; }
        }
        require(sawCastDrawSpell && castFinished, "Bound Dagger cast did not project Spell drawState or complete");
        {
            const auto bobSnap = combatView(2);
            require(presentationOf(bobSnap, 1, 1).drawState == 1,
                "Bound Dagger summon did not auto-set player drawState=Weapon");
        }

        // Alice swings Bound Dagger untargeted while Bob casts a self buff on the EXACT same tick!
        auto daggerAndSpell = host->service().prepareMeleeAttack(authority, makeSwing(1, std::nullopt, MeleeAttackType::Thrust, 0.9f),
            id<ServerTick>(tick));
        require(bool(daggerAndSpell), "Untargeted Bound Dagger swing was rejected");
        require(host->service().appendMagicUse(authority, makeEnchantCast(2, selfBuffItem),
            id<ServerTick>(tick), *daggerAndSpell), "Concurrent Bob spell onto Alice swing tick was rejected");
        stepTick(std::move(daggerAndSpell));
        std::set<uint8_t> daggerPhases;
        bool sawBobCast = false;
        for (int i = 0; i < 90; ++i)
        {
            const auto bobSnap = combatView(2);
            const auto& alicePose = presentationOf(bobSnap, 1, 1);
            const auto& bobPose = presentationOf(bobSnap, 1, 2);
            if (bobPose.cast != 0) sawBobCast = true;
            if (alicePose.phase >= 1 && alicePose.phase <= 4)
            {
                require(alicePose.group == "weapononehand" || alicePose.group == "shortbladeonehand",
                    "Bound Dagger swing projected wrong weapon group");
                daggerPhases.insert(alicePose.phase);
            }
            if (daggerPhases.contains(4) && sawBobCast) break;
            stepTick();
        }
        require(daggerPhases.contains(1) && daggerPhases.contains(2) && daggerPhases.contains(3) && daggerPhases.contains(4)
            && sawBobCast, "Untargeted Bound Dagger swing + concurrent Bob cast did not both replicate cleanly");

        // 7. Held heavy-swing charge visibility on peer + windup fast-forward on release!
        stepTick();
        float maxObservedCharge = 0.f;
        bool sawChargeState = false;
        for (int i = 0; i < 25; ++i)
        {
            const std::array hold{makeControl(1, 1, 1)}; // Chop held
            stepTick({}, hold);
            const auto bobSnap = combatView(2);
            const auto& alicePose = presentationOf(bobSnap, 1, 1);
            if (alicePose.chargeState == 1)
            {
                sawChargeState = true;
                maxObservedCharge = std::max(maxObservedCharge, alicePose.chargeCompletion);
                require(alicePose.group == "weapononehand" || alicePose.group == "shortbladeonehand"
                    || alicePose.group == "handtohand", "Held charge projected invalid weapon group");
            }
        }
        require(sawChargeState && maxObservedCharge > 0.5f,
            "Held heavy-swing charge was not projected to peer");
        {
            // Release on the exact tick attackIntent drops to 0: server fast-forwards straight past WindUp!
            auto fastSwing = host->service().prepareMeleeAttack(
                authority, makeSwing(1, std::nullopt, MeleeAttackType::Chop, 1.f), id<ServerTick>(tick));
            require(bool(fastSwing), "Fast-forwarded heavy swing rejected");
            const std::array releaseCtrl{makeControl(1, 1, 0)};
            stepTick(std::move(fastSwing), releaseCtrl);
            const auto bobSnap = combatView(2);
            const auto& alicePose = presentationOf(bobSnap, 1, 1);
            require(alicePose.phase >= 2 && alicePose.phase <= 3 && alicePose.chargeState == 0,
                "Held heavy swing did not fast-forward straight into Release phase on release tick");
            for (int i = 0; i < 60; ++i)
            {
                stepTick();
                if (presentationOf(combatView(2), 1, 1).phase == 4) break;
            }
        }

        // 8. Lockpick / Probe pickprobe validation & projection!
        {
            // Without lockpick equipped, attackIntent=5 must be ignored by server.
            const std::array badPick{makeControl(1, 1, 5)};
            stepTick({}, badPick);
            require(presentationOf(combatView(2), 1, 1).chargeState == 0,
                "Server projected pickprobe without a Lockpick or Probe equipped");
            // Equip Alice's starting lockpick into Slot_CarriedRight (EquipmentSlot::CarriedRight).
            auto proj = host->service().projectInventory(
                authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Alice inventory absent for lockpick equip");
            const auto lpProto = ItemPrototypeId::fromValue(MWWorld::inventoryRecordId(refId(lockpickItem))).value();
            const auto lpStack = std::ranges::find(proj->playerInventory.front().stacks, lpProto, &CanonicalItemStack::prototypeId);
            require(lpStack != proj->playerInventory.front().stacks.end(), "Lockpick stack absent");
            const auto* alicePlr = authority.findPlayer(id<PlayerId>(1));
            const uint64_t eqSeq = cmdSeq++;
            InventoryTransactionCommand eqCmd{id<PlayerId>(1), InventoryTransactionKind::EquipItem,
                std::nullopt, lpProto, lpStack->stackId, 1, EquipmentSlot::CarriedRight,
                proj->playerInventory.front().revision, std::nullopt, std::nullopt,
                alicePlr->transform().position(), std::nullopt};
            ServerCommandProposal eqProp(id<SessionId>(1), SessionGeneration::initial(),
                id<CommandSequence>(eqSeq), id<CommandId>(eqSeq), id<CanonicalRevision>(tick),
                EntityPrecondition(alicePlr->entityId(), alicePlr->entityRevision(), alicePlr->authorityEpoch()),
                InventoryCommandProposal(eqCmd));
            auto eqTx = host->service().prepareInventory(authority, eqProp);
            require(bool(eqTx), "Lockpick equip rejected");
            stepTick(std::move(eqTx));
            bool sawPickProbe = false;
            for (int i = 0; i < 6; ++i)
            {
                const std::array pickCtrl{makeControl(1, 1, 5)};
                stepTick({}, pickCtrl);
                const auto& alicePose = presentationOf(combatView(2), 1, 1);
                if (alicePose.chargeState == 5 && alicePose.group == "pickprobe" && alicePose.drawState == 1)
                    sawPickProbe = true;
            }
            require(sawPickProbe, "Equipped lockpick did not project pickprobe chargeState=5 to peer");
            // Unequip lockpick back to Hand-to-Hand for PvP melee check.
            auto proj2 = host->service().projectInventory(
                authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj2) && !proj2->playerInventory.empty(), "Alice inventory absent for lockpick unequip");
            const auto lpStack2 = std::ranges::find(proj2->playerInventory.front().stacks, lpProto, &CanonicalItemStack::prototypeId);
            require(lpStack2 != proj2->playerInventory.front().stacks.end(), "Equipped lockpick stack absent");
            const auto* alicePlr2 = authority.findPlayer(id<PlayerId>(1));
            const uint64_t uneqSeq = cmdSeq++;
            InventoryTransactionCommand uneqCmd{id<PlayerId>(1), InventoryTransactionKind::UnequipItem,
                std::nullopt, lpProto, lpStack2->stackId, 1, EquipmentSlot::CarriedRight,
                proj2->playerInventory.front().revision, std::nullopt, std::nullopt,
                alicePlr2->transform().position(), std::nullopt};
            ServerCommandProposal uneqProp(id<SessionId>(1), SessionGeneration::initial(),
                id<CommandSequence>(uneqSeq), id<CommandId>(uneqSeq), id<CanonicalRevision>(tick),
                EntityPrecondition(alicePlr2->entityId(), alicePlr2->entityRevision(), alicePlr2->authorityEpoch()),
                InventoryCommandProposal(uneqCmd));
            auto uneqTx = host->service().prepareInventory(authority, uneqProp);
            require(bool(uneqTx), "Lockpick unequip rejected");
            const std::array clearPick{makeControl(1, 1, 0)};
            stepTick(std::move(uneqTx), clearPick);
        }

        // 9. PvP Melee: self-target rejected; Alice targeting Bob emits PlayerMeleeCombatEvent to both peers!
        {
            require(!host->service().prepareMeleeAttack(authority,
                    makeSwing(1, std::nullopt, MeleeAttackType::Chop, 0.8f, id<PlayerId>(1)), id<ServerTick>(tick)),
                "Self-targeted PvP melee attack was accepted");
            auto pvpSwing = host->service().prepareMeleeAttack(authority,
                makeSwing(1, std::nullopt, MeleeAttackType::Chop, 0.8f, id<PlayerId>(2)), id<ServerTick>(tick));
            require(bool(pvpSwing), "Valid PvP melee attack against nearby peer was rejected");
            std::vector<ReliableCombatEventBatch> batches;
            stepTick(std::move(pvpSwing), {}, &batches);
            bool sawPvpEvent = false;
            for (int i = 0; i < 60 && !sawPvpEvent; ++i)
            {
                for (const auto& batch : batches)
                    for (const auto& ev : batch.playerEvents())
                        if (ev.attackerPlayerId == id<PlayerId>(1) && ev.targetPlayerId == id<PlayerId>(2))
                            sawPvpEvent = true;
                if (sawPvpEvent) break;
                batches.clear();
                stepTick({}, {}, &batches);
            }
            require(sawPvpEvent, "PvP melee swing against peer did not emit PlayerMeleeCombatEvent");
        }

        std::cout << "PASS exploration-combat-swings: drawState + held charge fast-forward + pickprobe + PvP melee "
                  << "+ untargeted Hand-to-Hand & Bound Dagger swings + concurrent attacks/casts + mid-swing restart verified\n";
    }

    void checkSummonSpells(const std::filesystem::path& scratch,
        const std::filesystem::path& config, const std::filesystem::path& settings)
    {
        if (std::filesystem::exists(scratch)) std::filesystem::remove_all(scratch);
        require(std::filesystem::create_directories(scratch), "Summon scratch creation failed");
        const auto extCell = [](int32_t x, int32_t y) {
            return CellId::exterior(id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), x, y);
        };
        const auto refId = [](std::string_view text) { return ESM::RefId::stringRefId(text); };

        const auto configArg = config.string();
        const char* loadoutArgs[]{"summon-spells", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();
        const auto findSummonItem = [&](ESM::RefId effectId) -> std::string {
            for (const auto& book : store.get<ESM::Book>())
                if (!book.mEnchant.empty() && book.mScript.empty())
                    if (const auto* ench = store.get<ESM::Enchantment>().search(book.mEnchant);
                        ench && (ench->mData.mType == ESM::Enchantment::CastOnce || ench->mData.mType == ESM::Enchantment::WhenUsed)
                        && ench->mEffects.mList.size() == 1
                        && ench->mEffects.mList.front().mData.mEffectID == effectId
                        && ench->mEffects.mList.front().mData.mRange == ESM::RT_Self)
                        return std::string(book.mId.getRefIdString());
            for (const auto& item : store.get<ESM::Clothing>())
                if (!item.mEnchant.empty() && item.mScript.empty())
                    if (const auto* ench = store.get<ESM::Enchantment>().search(item.mEnchant);
                        ench && ench->mData.mType == ESM::Enchantment::WhenUsed
                        && ench->mEffects.mList.size() == 1
                        && ench->mEffects.mList.front().mData.mEffectID == effectId
                        && ench->mEffects.mList.front().mData.mRange == ESM::RT_Self)
                        return std::string(item.mId.getRefIdString());
            return {};
        };
        const std::string ghostItem = findSummonItem(ESM::MagicEffect::SummonAncestralGhost);
        const std::string skeletonItem = findSummonItem(ESM::MagicEffect::SummonSkeletalMinion);
        const std::string scampItem = findSummonItem(ESM::MagicEffect::SummonScamp);
        require(!skeletonItem.empty() || !scampItem.empty(), "Expected stock summon scroll/item absent");

        const auto manifest = ContentManifest::createOpenWorld(testContentManifestId(),
            id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto seydaExt = extCell(-2, -9);
        const auto seydaEngine = ESM::RefId::esm3ExteriorCell(-2, -9);

        std::vector<std::string> startItems;
        if (!ghostItem.empty()) startItems.push_back(ghostItem);
        if (!skeletonItem.empty()) startItems.push_back(skeletonItem);
        if (!scampItem.empty()) startItems.push_back(scampItem);

        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "exterior -2 -9\ndoors auto\ncell exterior:1:-2:-9\nareas auto\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "authored_ai 1\nstories auto\nstarting_items " << startItems.size() << "\n";
            for (const auto& item : startItems)
                out << std::quoted(item) << " 2 -1\n";
        }

        std::array<float, 3> spotPos{};
        bool foundSpot = false;
        for (const auto& a : content.placedActors(seydaEngine))
            if (a.mRef.mRefID == refId("fargoth"))
            {
                spotPos = {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]};
                foundSpot = true;
                break;
            }
        require(foundSpot, "Fargoth placement absent");
        const auto toTransform = [](CellId cell, float x, float y, float z) {
            const auto zero = Turn32::fromValue(0);
            return Transform(cell,
                Position3(std::llround(double(x) * 1024), std::llround(double(y) * 1024), std::llround(double(z) * 1024)),
                Orientation3(zero, zero, zero));
        };

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4),
                toTransform(seydaExt, spotPos[0] + float(i) * 80.f, spotPos[1] + 220.f, spotPos[2] + 8.f),
                LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        // A third enrolled player has no session or entity during either self-range summon.
        for (uint64_t i : {1, 2, 3})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 90));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifestId}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{});

        const auto catalog = host->characterContent(manifestId, entities[0].transform(), entities[0].transform());
        require(bool(catalog), "Summon catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : store.get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : store.get<ESM::Class>())
            if (Misc::StringUtils::ciEqual(value.mId.getRefIdString(), "sorcerer"))
                if (auto cid = characterRecordId(value.mId.getRefIdString()))
                    if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : store.get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "Summon test character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "SummonBob" : "SummonAlice"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Summon test chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Summon test character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));

        CanonicalWorldTimeState initTime;
        initTime.daysPassed = 1; initTime.day = 16; initTime.month = 7; initTime.year = 427;
        initTime.millisecondsSinceMidnight = 12 * 3600 * 1000;
        auto baseWorld = CanonicalWorldState::create(initTime).value();
        auto worldState = host->environment()->advance(host->environment()->initialize(baseWorld), id<ServerTick>(1));
        uint64_t tick = 2, cmdSeq = 1;
        host->service().synchronizeCells(authority);

        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {}) {
            const auto nextWorld = host->environment()->advance(worldState, id<ServerTick>(tick));
            auto step = host->service().prepareNativeTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(cmd), &nextWorld);
            require(bool(step), "Summon tick failed to prepare");
            // Exercise production pre-commit projection (including ticks where membership changes).
            for (uint64_t viewer : { 1ull, 2ull })
            {
                auto preInv = host->service().projectInventory(
                    authority, id<SessionId>(viewer), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get());
                require(bool(preInv), "Summon pre-commit inventory projection failed");
                auto preCombat = host->service().projectCombat(
                    authority, id<SessionId>(viewer), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get());
                require(bool(preCombat), "Summon pre-commit combat projection failed");
                (void)host->service().projectCombatEvents(
                    authority, id<SessionId>(viewer), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get());
            }
            const auto motions = step->playerMotions();
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Summon tick failed to commit");
            worldState = nextWorld;
            for (const auto& motion : motions)
            {
                const size_t idx = motion.player.value() - 1;
                entities[idx] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(
                    entities[idx], id<ServerTick>(tick), motion.root, motion.velocity, motion.mode));
            }
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
            ++tick;
        };
        const auto spellHash = [](std::string_view text) {
            uint64_t hash = 14695981039346656037ull;
            for (unsigned char c : text)
            {
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                hash = (hash ^ c) * 1099511628211ull;
            }
            return hash;
        };
        const auto makeSpellCast = [&](uint64_t player, std::string_view spellRecord) {
            auto proj = host->service().projectInventory(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Inventory projection absent");
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientMagicUseCommand cmd{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                MagicUseSourceKind::Spell, spellHash(spellRecord), MagicUseTargetKind::Self,
                0, id<ServerTick>(tick), id<CombatRevision>(tick), id<CombatRevision>(tick),
                proj->playerInventory.front().revision};
            return ServerCommandProposal(id<SessionId>(player), SessionGeneration::initial(),
                cmd.commandSequence, cmd.commandId, cmd.observedCanonicalRevision,
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                MagicUseCommandProposal(cmd));
        };
        const auto makeEnchantCast = [&](uint64_t player, const std::string& itemRecord) {
            auto proj = host->service().projectInventory(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Inventory projection absent");
            const auto proto = ItemPrototypeId::fromValue(MWWorld::inventoryRecordId(refId(itemRecord))).value();
            const auto stack = std::ranges::find(proj->playerInventory.front().stacks, proto, &CanonicalItemStack::prototypeId);
            require(stack != proj->playerInventory.front().stacks.end(), "Summon enchanted item stack absent");
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientMagicUseCommand cmd{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                MagicUseSourceKind::EnchantedItem, stack->stackId.value(), MagicUseTargetKind::Self,
                0, id<ServerTick>(tick), id<CombatRevision>(tick), id<CombatRevision>(tick),
                proj->playerInventory.front().revision};
            return ServerCommandProposal(id<SessionId>(player), SessionGeneration::initial(),
                cmd.commandSequence, cmd.commandId, cmd.observedCanonicalRevision,
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                MagicUseCommandProposal(cmd));
        };
        const auto collectDynamicSpawns = [&](uint64_t viewer) {
            auto inv = host->service().projectInventory(
                authority, id<SessionId>(viewer), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(inv) && !inv->groundItems.empty() && inv->equipment.has_value(),
                "Observer projection absent while checking summons");
            std::vector<NativeActorSpawn> found;
            const auto scan = [&](const ReliableGroundItemBaseline& g) {
                for (const auto& sp : g.actorSpawns)
                    if ((sp.placement >> 62) == 3) found.push_back(sp);
            };
            scan(inv->groundItems.front());
            for (const auto& nb : inv->groundItems.front().neighbors) scan(nb);
            return std::pair{found, std::move(*inv)};
        };

        // 1. Cast stock "summon ancestral ghost" spell (Sorcerer starts with it) OR ghost scroll under stories auto.
        auto castGhost = host->service().prepareMagicUse(authority, makeSpellCast(1, "summon ancestral ghost"), id<ServerTick>(tick));
        if (!castGhost && !ghostItem.empty())
            castGhost = host->service().prepareMagicUse(authority, makeEnchantCast(1, ghostItem), id<ServerTick>(tick));
        require(bool(castGhost), "Summon Ancestral Ghost cast was rejected under stories auto");
        stepTick(std::move(castGhost));
        for (int i = 0; i < 60; ++i)
        {
            stepTick();
            if (!collectDynamicSpawns(2).first.empty()) break;
        }
        {
            auto [spawns, inv] = collectDynamicSpawns(2);
            require(!spawns.empty(), "Summon Ancestral Ghost did not spawn dynamic actor in actorSpawns");
            const uint64_t summonId = spawns.front().placement;
            const auto eq = std::ranges::find(inv.equipment->actors, summonId,
                [](const auto& a) { return a.actor.value(); });
            const auto mo = std::ranges::find(inv.equipment->motions, summonId, &NativeActorMotion::placement);
            require(eq != inv.equipment->actors.end() && mo != inv.equipment->motions.end(),
                "Summoned ghost missing from equipment or motion projection");
            auto combat = host->service().projectCombat(
                authority, id<SessionId>(2), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(combat), "Combat snapshot absent after ghost summon");
            const auto ca = std::ranges::find(combat->actors(), summonId,
                [](const auto& a) { return a.actorId.value(); });
            require(ca != combat->actors().end() && !ca->dead && ca->health > 0.f,
                "Summoned ghost missing or dead in combat projection");
        }

        // 2. Also cast a non-casting bipedal summon (Skeletal Minion or Scamp) from Bob to verify animation binding!
        const std::string& secondItem = !skeletonItem.empty() ? skeletonItem : scampItem;
        auto castSecond = host->service().prepareMagicUse(authority, makeEnchantCast(2, secondItem), id<ServerTick>(tick));
        require(bool(castSecond), "Second summon item cast was rejected under stories auto");
        stepTick(std::move(castSecond));
        for (int i = 0; i < 60; ++i)
        {
            stepTick();
            if (collectDynamicSpawns(1).first.size() >= 2) break;
        }
        const auto [bothSpawns, bothInv] = collectDynamicSpawns(1);
        require(bothSpawns.size() >= 2, "Second summon (skeleton/scamp) did not spawn alongside ghost");

        // 3. Tick 20 frames with both summons active, then verify sparse TS3WLD01 restart recovery preserves them!
        for (int i = 0; i < 20; ++i) stepTick();
        const auto savedBytes = image(host->service());
        host.reset();
        host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, savedBytes);
        host->service().synchronizeCells(authority);
        for (int i = 0; i < 10; ++i) stepTick();
        const auto [recoveredSpawns, recoveredInv] = collectDynamicSpawns(1);
        require(recoveredSpawns.size() == bothSpawns.size(),
            "Restart recovery lost active dynamic summons");

        std::cout << "PASS exploration-summon-spells: open-world stories-auto summon casting ("
                  << bothSpawns.size() << " summons: ghost + " << secondItem
                  << "), projection, AI ticking, and restart recovery verified\n";
    }

    void checkEyeOfFear(InventoryHost& host, const CanonicalWorldState& world,
        CellId cell, uint64_t& tick, std::optional<uint64_t> victim)
    {
        // Stand south of the NPC, or underwater off Seyda Neen for the submerged cast.
        const uint64_t caster = victim ? 1 : 2;
        const auto target = victim ? dynamic_cast<const InventoryService&>(host.service())
            .actorCollisionScene().forActor(*victim).snapshot().mPosition : std::array<float, 3>{-8704, -72960, -220};
        const auto zero = Turn32::fromValue(0);
        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t player : {1, 2})
        {
            const Transform root(cell, Position3(std::llround((target[0] + (player - 1) * 70.f) * 1024),
                std::llround((target[1] - 60.f) * 1024), std::llround((target[2] + 4.f) * 1024)),
                Orientation3(zero, zero, zero));
            entities.emplace_back(id<PlayerId>(player), id<EntityId>(player), id<AppearanceId>(4),
                root, LinearVelocity3(0, 0, 0), EntityRevision::initial(), id<AuthorityEpoch>(caster + 1), id<ServerTick>(tick));
            sessions.emplace_back(id<SessionId>(player), SessionGeneration::initial(),
                id<PlayerId>(player), id<EntityId>(player), std::nullopt);
        }
        // Player 3 is registered but has no canonical entity in this session.
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        host.service().synchronizeCells(authority);
        const auto session = id<SessionId>(caster);
        const auto source = characterRecordId("eye of fear").value();
        const auto* player = authority.findPlayer(id<PlayerId>(caster));
        const uint64_t focusedPeer = victim ? 2u : 1u;
        const ClientMagicUseCommand use{session, SessionGeneration::initial(), id<CommandSequence>(1),
            id<CommandId>(1), id<CanonicalRevision>(tick), MagicUseSourceKind::Spell, source,
            MagicUseTargetKind::Player, focusedPeer,
            id<ServerTick>(tick), id<CombatRevision>(tick), id<CombatRevision>(tick), InventoryRevision::initial()};
        const ServerCommandProposal proposal(session, use.sessionGeneration, use.commandSequence,
            use.commandId, use.observedCanonicalRevision,
            EntityPrecondition(player->entityId(), player->entityRevision(), player->authorityEpoch()),
            MagicUseCommandProposal(use));
        auto command = host.service().prepareMagicUse(authority, proposal, id<ServerTick>(tick));
        require(bool(command), "Eye of Fear was rejected");
        const auto dropPeer = [&](uint64_t peerId) {
            std::erase_if(entities, [&](const auto& e) { return e.playerId().value() == peerId; });
            std::erase_if(sessions, [&](const auto& s) { return s.playerId().value() == peerId; });
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host.service().synchronizeCells(authority);
        };
        bool released = false;
        bool droppedDuringWindup = false;
        for (int frame = 0; frame < 150; ++frame)
        {
            const auto now = id<ServerTick>(tick++);
            auto step = host.service().prepareNativeTick(authority, now, 1.f / 30.f, std::move(command), &world);
            require(bool(step), "Eye of Fear tick failed to prepare");
            const auto events = host.service().projectCombatEvents(authority, session, now, id<CanonicalRevision>(now.value()), step.get());
            const auto motions = step->playerMotions();
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Eye of Fear tick failed to commit");
            for (const auto& motion : motions)
            {
                auto it = std::ranges::find(entities, motion.player, &CanonicalPlayerEntityState::playerId);
                require(it != entities.end(), "Eye of Fear motion player missing");
                *it = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(
                    *it, now, motion.root, motion.velocity, motion.mode));
            }
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            const auto bytes = host.service().inventoryImage();
            const auto save = decodeSparseWorldSave({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
            if (std::ranges::none_of(save.global.powers, [&](const auto& power) {
                    return power.actor == caster - 1 && power.source == source;
                }))
            {
                // For the submerged run, disconnect the focused peer during windup to verify
                // directional RT_Target casts are not cancelled before release.
                if (!victim && !droppedDuringWindup)
                {
                    droppedDuringWindup = true;
                    dropPeer(focusedPeer);
                }
                continue;
            }
            const auto& flights = save.global.projectiles;
            const auto bolt = std::ranges::find_if(flights, [&](const auto& flight) {
                return flight.casterKind == 1 && flight.caster == caster && flight.source == source;
            });
            if (!victim)
            {
                require(droppedDuringWindup && bolt == flights.end(), "Submerged Eye of Fear released a bolt");
                return;
            }
            if (!released)
            {
                require(bolt != flights.end() && bolt->targetKind == 0 && bolt->target == 0
                    && bolt->step[1] > 0 && std::abs(bolt->step[0]) < 0.001f
                    && std::abs(bolt->step[2]) < 0.001f, "Eye of Fear followed the focused peer instead of facing north");
                released = true;
                // The focused peer disconnects while the bolt is in flight.
                dropPeer(focusedPeer);
                continue;
            }
            if (bolt != flights.end()) continue;
            require(events && std::ranges::any_of(events->magicImpactCues(), [&](const auto& cue) {
                return cue.casterKind == 1 && cue.caster == caster && cue.command == use.commandId.value()
                    && cue.range == ESM::RT_Target && cue.targetKind == 2 && cue.target == *victim && cue.outcome == 0;
            }), "Eye of Fear did not replicate its application to the NPC");
            const auto impacted = decodeSavedCellState(save.cellBlobs.at(cell));
            const auto npc = std::ranges::find(impacted.npcs, *victim, &SavedNpcState::placementId);
            require(npc != impacted.npcs.end() && std::ranges::any_of(npc->timedEffects, [&](const auto& effect) {
                return effect.source == source && effect.caster == caster && effect.casterKind == 1
                    && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::DemoralizeHumanoid))
                    && effect.magnitude > 0;
            }), "Eye of Fear did not apply Demoralize Humanoid to the NPC in its path");
            return;
        }
        throw std::runtime_error("Eye of Fear did not finish its cast and flight");
    }

    void checkDynamicPlayerEnrollment(const std::filesystem::path& scratch,
        const std::filesystem::path& config, const std::filesystem::path& settings)
    {
        const auto configText = config.string();
        const char* arguments[]{"tes3mp_dynamic_enrollment", "--config", configText.c_str()};
        Loadout content(readLoadoutOptions(3, arguments));
        const auto& store = content.store();
        const auto manifest = ContentManifest::createOpenWorld(
            ContentManifestId::fromHex("99223344556677889900aabbccddeeff00112233445566778899aabbccddeeff").value(),
            id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto seydaExt = CellId::exterior(id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), -2, -9);
        const auto seydaEngine = ESM::RefId::esm3ExteriorCell(-2, -9);

        std::filesystem::create_directories(scratch);
        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "exterior -2 -9\ndoors auto\ncell exterior:1:-2:-9\nareas auto\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "authored_ai 1\nstories auto\nstarting_items 2 \"common_shirt_01\" 1 8 \"common_pants_01\" 1 9\n";
        }

        std::array<float, 3> spotPos{};
        uint64_t fargothId = 0;
        uint64_t dockGuardId = 0;
        for (const auto& a : content.placedActors(seydaEngine))
        {
            if (a.mRef.mRefID == ESM::RefId::stringRefId("fargoth"))
            {
                spotPos = {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]};
                fargothId = a.mIdentity;
            }
            if (a.mRef.mRefID == ESM::RefId::stringRefId("chargen dock guard")) dockGuardId = a.mIdentity;
        }
        require(fargothId && dockGuardId, "Seyda Neen test NPC placement absent");
        const auto toTransform = [](CellId cell, float x, float y, float z) {
            const auto zero = Turn32::fromValue(0);
            return Transform(cell,
                Position3(std::llround(double(x) * 1024), std::llround(double(y) * 1024), std::llround(double(z) * 1024)),
                Orientation3(zero, zero, zero));
        };

        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;

        // 1. Boot with ZERO registered players (fresh wiped server!).
        auto emptyRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, {}));
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *emptyRegistry, *crypto, std::span<const std::byte>{});
        require(!host->service().inventoryImage().empty(), "0-player boot produced empty inventory image");
        require(!host->service().hasEnrolledPlayer(id<PlayerId>(1)), "Unexpected player enrolled at 0-player boot");
        require(!host->service().hasPersonalDialogue(), "Personal dialogue unexpectedly active at 0 players");

        // Tick 0-player world cleanly before anyone joins.
        CanonicalWorldTimeState initTime;
        initTime.daysPassed = 1; initTime.day = 16; initTime.month = 7; initTime.year = 427;
        initTime.millisecondsSinceMidnight = 12 * 3600 * 1000;
        auto envWorld = host->environment()->initialize(CanonicalWorldState::create(initTime).value());
        auto emptyAuthority = std::get<CanonicalServerState>(createCanonicalServerState({}, {}));
        uint64_t tick = 1;
        for (int i = 0; i < 3; ++i)
        {
            auto prepared = host->service().prepareNativeTick(emptyAuthority, id<ServerTick>(tick), 1.f / 30.f, {}, &envWorld);
            require(prepared && prepared->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "0-player native tick failed");
            ++tick;
        }

        // 2. Verify atomic enrollment rollback leaves image and state identical.
        const auto beforeImage = image(host->service());
        require(host->service().enrollPlayer(id<PlayerId>(1)), "Initial Player 1 enrollment failed");
        require(host->service().hasEnrolledPlayer(id<PlayerId>(1)) && host->service().hasPersonalDialogue(),
            "Enrolled Player 1 missing or personal dialogue inactive");
        host->service().unenrollLastPlayer(id<PlayerId>(1));
        require(!host->service().hasEnrolledPlayer(id<PlayerId>(1)) && !host->service().hasPersonalDialogue(),
            "Rollback failed to remove Player 1");
        require(image(host->service()) == beforeImage, "Rollback failed to restore prior sparse save image");

        // 3. Dynamically enroll Player 1 and Player 2, verify join projection, complete chargen, tick, save, restart!
        require(host->service().enrollPlayer(id<PlayerId>(1)), "Player 1 dynamic enrollment failed");
        require(host->service().enrollPlayer(id<PlayerId>(2)), "Player 2 dynamic enrollment failed");

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4),
                toTransform(seydaExt, spotPos[0] + float(i) * 80.f, spotPos[1] + 220.f, spotPos[2] + 8.f),
                LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), id<ServerTick>(tick));
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        for (uint64_t s : {1, 2})
        {
            auto inv = host->service().projectInventory(authority, id<SessionId>(s), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            auto comb = host->service().projectCombat(authority, id<SessionId>(s), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(inv) && bool(comb), "Join projection failed for dynamically enrolled player");
        }

        const auto catalog = host->characterContent(manifestId, entities[0].transform(), entities[0].transform());
        require(bool(catalog), "Character catalog unavailable after 0-player boot");
        const auto* race = catalog->find(id<RaceRecordId>(characterRecordId("khajiit").value()));
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : store.get<ESM::Class>())
            if (auto cid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : store.get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && !race->appearances.empty() && cls && sign, "Character creation catalog choices unavailable");

        std::vector<PersistedPlayerIdentity> persistedRecords;
        const auto ringProto = ItemPrototypeId::fromValue(
            MWWorld::inventoryRecordId(ESM::RefId::stringRefId("ring_keley"))).value();
        const auto shirtProto = ItemPrototypeId::fromValue(
            MWWorld::inventoryRecordId(ESM::RefId::stringRefId("common_shirt_01"))).value();
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "FreshBob" : "FreshAlice"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{{ringProto}}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Dynamic chargen choice failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            // Non-quest items must be rejected atomically on character completion.
            const std::array<ItemPrototypeId, 1> invalidQuestItems{shirtProto};
            require(!host->service().prepareCharacterCompletion(
                authority, id<PlayerId>(i + 1), profile, id<ServerTick>(tick), invalidQuestItems),
                "Non-quest item unexpectedly accepted during character completion");
            const std::array<ItemPrototypeId, 1> acquiredRing{ringProto};
            auto done = host->service().prepareCharacterCompletion(
                authority, id<PlayerId>(i + 1), profile, id<ServerTick>(tick), acquiredRing);
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Dynamic character completion commit failed");
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 51));
            persistedRecords.push_back({{id<PlayerId>(i + 1), id<EntityId>(i + 1), id<AppearanceId>(4), manifestId},
                digest, entities[i], std::move(profile), i ? "FreshBob" : "FreshAlice"});
        }

        const auto playerHasRing = [&](uint64_t s) -> bool {
            const auto inv = host->service().projectInventory(authority, id<SessionId>(s), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            if (!inv || inv->playerInventory.empty()) return false;
            return std::ranges::any_of(inv->playerInventory.front().stacks, [&](const auto& st) {
                return st.prototypeId == ringProto && st.count == 1;
            });
        };
        require(playerHasRing(1) && playerHasRing(2),
            "Both dynamically enrolled players must receive their per-player Fargoth's Ring on completion");

        // Enroll Player 3 without chargen ring, verify barrel still holds ring_keley,
        // Player 3 CAN take ring_keley from the barrel, and Player 1 CANNOT take a 2nd copy from the same valid spot.
        require(host->service().enrollPlayer(id<PlayerId>(3)), "Player 3 dynamic enrollment failed");
        entities.emplace_back(id<PlayerId>(3), id<EntityId>(3), id<AppearanceId>(4),
            toTransform(seydaExt, spotPos[0] + 240.f, spotPos[1] + 220.f, spotPos[2] + 8.f),
            LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), id<ServerTick>(tick));
        sessions.emplace_back(id<SessionId>(3), SessionGeneration::initial(), id<PlayerId>(3), id<EntityId>(3), std::nullopt);
        authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        {
            auto profile3 = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices3{
                SetCharacterName{"FreshCarol"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices3)
            {
                auto next = applyCharacterCreation(profile3, *catalog, {profile3.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Player 3 chargen choice failed");
                profile3 = std::get<CharacterProfile>(std::move(next));
            }
            auto done3 = host->service().prepareCharacterCompletion(
                authority, id<PlayerId>(3), profile3, id<ServerTick>(tick));
            require(done3 && done3->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Player 3 completion commit failed");
            CredentialDigest digest3; digest3.bytes.fill(std::byte(53));
            persistedRecords.push_back({{id<PlayerId>(3), id<EntityId>(3), id<AppearanceId>(4), manifestId},
                digest3, entities[2], std::move(profile3), "FreshCarol"});
        }
        require(!playerHasRing(3), "Player 3 completed without ring_keley and must not receive it yet");

        std::optional<ContainerId> barrelId;
        std::optional<Position3> barrelWirePos;
        {
            const auto inv1 = host->service().projectInventory(authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(inv1), "Player 1 inventory projection missing");
            for (const auto& cont : inv1->containers)
                for (const auto& st : cont.stacks)
                    if (st.prototypeId == ringProto && st.count == 1)
                    {
                        barrelId = cont.container;
                        barrelWirePos = cont.position;
                    }
        }
        require(barrelId && barrelWirePos, "chargen barrel fatigue must retain ring_keley after Players 1 & 2 acquired it");
        const auto nearBarrel = toTransform(seydaExt,
            float(double(barrelWirePos->x()) / 1024.0) + 32.f,
            float(double(barrelWirePos->y()) / 1024.0),
            float(double(barrelWirePos->z()) / 1024.0) + 12.f);
        uint64_t nextCmd = 1;
        const auto tryTakeRing = [&](uint64_t player) -> bool {
            entities[player - 1] = CanonicalPlayerEntityState(id<PlayerId>(player), id<EntityId>(player), id<AppearanceId>(4),
                nearBarrel, LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), id<ServerTick>(tick));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
            const auto proj = host->service().projectInventory(authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Barrel take projection missing");
            const auto contIt = std::ranges::find(proj->containers, *barrelId, &ReliableContainerInventoryBaseline::container);
            require(contIt != proj->containers.end(), "chargen barrel fatigue absent from projection");
            const auto stIt = std::ranges::find(contIt->stacks, ringProto, &CanonicalItemStack::prototypeId);
            require(stIt != contIt->stacks.end() && stIt->count == 1, "ring_keley absent from chargen barrel fatigue");
            const uint64_t seq = nextCmd++;
            InventoryTransactionCommand take{
                id<PlayerId>(player), InventoryTransactionKind::TakeFromContainer, *barrelId,
                ringProto, stIt->stackId, 1, std::nullopt, proj->playerInventory.front().revision,
                contIt->revision, std::nullopt, nearBarrel.position(), std::nullopt};
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(id<EntityId>(player), EntityRevision::initial(), AuthorityEpoch::initial()),
                InventoryCommandProposal(take));
            auto staged = host->service().prepareInventory(authority, prop);
            if (!staged) return false;
            auto tickPrepared = host->service().prepareNativeTick(
                authority, id<ServerTick>(tick), 1.f / 30.f, std::move(staged), &envWorld);
            require(tickPrepared && tickPrepared->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Quest ring take commit failed");
            ++tick;
            return true;
        };
        require(tryTakeRing(3) && playerHasRing(3),
            "Player 3 without chargen ring must be able to acquire ring_keley from chargen barrel fatigue");
        require(!tryTakeRing(1),
            "Duplicate Fargoth's Ring pickup from barrel must be rejected after chargen acquisition");

        // Verify Player 1 can immediately turn in their chargen-acquired Fargoth's Ring to Fargoth!
        {
            entities[0] = CanonicalPlayerEntityState(id<PlayerId>(1), id<EntityId>(1), id<AppearanceId>(4),
                toTransform(seydaExt, spotPos[0] + 36.f, spotPos[1], spotPos[2] + 4.f),
                LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), id<ServerTick>(tick));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
            const auto views = host->service().projectPersonalDialogue(
                authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            uint64_t ringStory = 0;
            for (const auto& v : views)
                for (const auto& t : v.topics)
                    if (Misc::StringUtils::ciEqual(t, "ring")) ringStory = v.story;
            require(ringStory != 0, "MS_FargothRing story missing for dynamically enrolled Player 1");
            const auto talkFargoth = [&](int32_t choice) {
                const auto curViews = host->service().projectPersonalDialogue(
                    authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
                const auto vIt = std::ranges::find(curViews, ringStory, &ReliablePersonalDialogue::story);
                require(vIt != curViews.end(), "Fargoth story view missing");
                const uint64_t seq = nextCmd++;
                ClientDialogueIntent di{id<SessionId>(1), SessionGeneration::initial(),
                    id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                    DialogueIntent{ringStory, fargothId, 1, vIt->revision, "ring", choice}};
                ServerCommandProposal prop(id<SessionId>(1), SessionGeneration::initial(),
                    id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                    EntityPrecondition(id<EntityId>(1), EntityRevision::initial(), AuthorityEpoch::initial()),
                    DialogueIntentCommandProposal{di});
                std::unique_ptr<PreparedNativeInventory> staged;
                require(host->service().appendDialogueIntent(authority, prop, staged, &envWorld),
                    "Fargoth ring dialogue rejected for chargen-acquired ring");
                auto tickPrepared = host->service().prepareNativeTick(
                    authority, id<ServerTick>(tick), 1.f / 30.f, std::move(staged), &envWorld);
                require(tickPrepared && tickPrepared->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                    == CanonicalDurabilityResult::Committed, "Fargoth ring dialogue commit failed");
                ++tick;
            };
            talkFargoth(-1);
            talkFargoth(2);
            const auto afterViews = host->service().projectPersonalDialogue(
                authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            const auto vIt = std::ranges::find(afterViews, ringStory, &ReliablePersonalDialogue::story);
            require(vIt != afterViews.end()
                && std::ranges::any_of(vIt->quests, [](const auto& q) {
                    return Misc::StringUtils::ciEqual(q.topic, "MS_FargothRing") && q.index == 100;
                }) && !playerHasRing(1) && playerHasRing(2) && playerHasRing(3),
                "Player 1 Fargoth ring turn-in failed or disturbed Players 2 & 3");
        }

        host->service().synchronizeCells(authority);
        for (int i = 0; i < 5; ++i)
        {
            auto prepared = host->service().prepareNativeTick(authority, id<ServerTick>(tick), 1.f / 30.f, {}, &envWorld);
            require(prepared && prepared->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Post-enrollment native tick failed");
            ++tick;
        }

        // 4. Restart from TS3WLD01 sparse save with the two newly enrolled players in players.txt!
        const auto savedBytes = image(host->service());
        host.reset();
        auto restartedRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, persistedRecords));
        host = std::make_unique<InventoryHost>(descriptor, manifest, *restartedRegistry, *crypto, savedBytes);
        require(host->service().hasEnrolledPlayer(id<PlayerId>(1)) && host->service().hasEnrolledPlayer(id<PlayerId>(2))
            && host->service().hasEnrolledPlayer(id<PlayerId>(3)),
            "Restarted host missing dynamically enrolled players");
        host->service().synchronizeCells(authority);
        for (int i = 0; i < 3; ++i)
        {
            auto prepared = host->service().prepareNativeTick(authority, id<ServerTick>(tick), 1.f / 30.f, {}, &envWorld);
            require(prepared && prepared->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Post-restart native tick failed");
            ++tick;
        }
        for (uint64_t s : {1, 2, 3})
        {
            auto inv = host->service().projectInventory(authority, id<SessionId>(s), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            auto comb = host->service().projectCombat(authority, id<SessionId>(s), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(inv) && bool(comb), "Post-restart projection failed");
            if (s == 1)
                require(!playerHasRing(s), "Post-restart Player 1 unexpectedly regained turned-in ring");
            else
                require(playerHasRing(s), "Post-restart dynamically enrolled player lost Fargoth's Ring");
        }
        checkEyeOfFear(*host, envWorld, seydaExt, tick, dockGuardId);
        checkEyeOfFear(*host, envWorld, seydaExt, tick, std::nullopt);
        std::cout << "PASS exploration-dynamic-player-enrollment: 0-player boot, rollback, dynamic 2-player join/chargen, and sparse restart verified\n";
    }

    void checkDeathHostilityReset(const std::filesystem::path& scratch,
        const std::filesystem::path& config, const std::filesystem::path& settings)
    {
        if (std::filesystem::exists(scratch)) std::filesystem::remove_all(scratch);
        require(std::filesystem::create_directories(scratch), "Death-hostility scratch creation failed");
        const auto extCell = [](int32_t x, int32_t y) {
            return CellId::exterior(id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), x, y);
        };
        const auto configArg = config.string();
        const char* loadoutArgs[]{"death-hostility-reset", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();

        const auto seydaExt = extCell(-2, -9);
        const auto seydaEngine = ESM::RefId::esm3ExteriorCell(-2, -9);
        struct PlacedSpot { uint64_t identity = 0; std::array<float, 3> pos{}; };
        PlacedSpot guardSpot{};
        std::set<uint64_t> guardIds;
        for (const auto& a : content.placedActors(seydaEngine))
            if (const auto* npc = store.get<ESM::NPC>().search(a.mRef.mRefID);
                npc && npc->mClass == "Guard")
            {
                guardIds.insert(a.mIdentity);
                if (guardSpot.identity == 0 && npc->mAiData.mFight < 80
                    && !Misc::StringUtils::ciEqual(a.mRef.mRefID.getRefIdString(), "chargen dock guard")
                    && !Misc::StringUtils::ciEqual(a.mRef.mRefID.getRefIdString(), "chargen boat guard 1")
                    && !Misc::StringUtils::ciEqual(a.mRef.mRefID.getRefIdString(), "chargen boat guard 2"))
                    guardSpot = {a.mIdentity, {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}};
            }
        require(guardSpot.identity != 0, "Expected Seyda Neen Guard placement absent");

        std::string meleeWeapon;
        for (const auto& w : store.get<ESM::Weapon>())
            if (w.mData.mType == ESM::Weapon::LongBladeOneHand && !w.mModel.empty()
                && w.mScript.empty() && w.mEnchant.empty() && w.mData.mSlash[1] >= 12)
            { meleeWeapon = w.mId.getRefIdString(); break; }
        require(!meleeWeapon.empty(), "Expected stock one-handed long blade absent");

        const auto manifest = ContentManifest::createOpenWorld(testContentManifestId(),
            id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();

        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "exterior -2 -9\ndoors auto\ncell exterior:1:-2:-9\nareas auto\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "authored_ai 1\nstarting_items 1\n"
                << std::quoted(meleeWeapon) << " 1 " << int(MWWorld::InventoryStore::Slot_CarriedRight) << "\n";
        }

        const auto toTransform = [](CellId cell, float x, float y, float z) {
            const auto zero = Turn32::fromValue(0);
            return Transform(cell,
                Position3(std::llround(double(x) * 1024), std::llround(double(y) * 1024), std::llround(double(z) * 1024)),
                Orientation3(zero, zero, zero));
        };

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        entities.emplace_back(id<PlayerId>(1), id<EntityId>(1), id<AppearanceId>(4),
            toTransform(seydaExt, guardSpot.pos[0] + 64.f, guardSpot.pos[1], guardSpot.pos[2] + 8.f),
            LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
        entities.emplace_back(id<PlayerId>(2), id<EntityId>(2), id<AppearanceId>(4),
            toTransform(seydaExt, guardSpot.pos[0] - 72.f, guardSpot.pos[1], guardSpot.pos[2] + 8.f),
            LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
        for (uint64_t i : {1, 2})
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 95));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifestId}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(
            descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{}, true);

        const auto catalog = host->characterContent(manifestId, entities[0].transform(), entities[0].transform());
        require(bool(catalog), "Death-hostility catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : store.get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : store.get<ESM::Class>())
            if (Misc::StringUtils::ciEqual(value.mId.getRefIdString(), "sorcerer"))
                if (auto cid = characterRecordId(value.mId.getRefIdString()))
                    if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : store.get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "Death-hostility character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "GuardBob" : "GuardAlice"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Death-hostility chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Death-hostility character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));

        CanonicalWorldTimeState initTime;
        initTime.daysPassed = 1; initTime.day = 16; initTime.month = 7; initTime.year = 427;
        initTime.millisecondsSinceMidnight = 12 * 3600 * 1000;
        auto baseWorld = CanonicalWorldState::create(initTime).value();
        auto worldState = host->environment()->advance(host->environment()->initialize(baseWorld), id<ServerTick>(1));
        uint64_t tick = 2, cmdSeq = 1;
        host->service().synchronizeCells(authority);

        const auto syncPos = [&](uint64_t playerNum, const Transform& dest,
            LocomotionMode mode = LocomotionMode::Walk) {
            const size_t idx = playerNum - 1;
            entities[idx] = CanonicalPlayerEntityState(entities[idx].playerId(), entities[idx].entityId(),
                entities[idx].appearanceId(), dest, LinearVelocity3(0, 0, 0),
                entities[idx].entityRevision(), *entities[idx].authorityEpoch().next(), id<ServerTick>(tick), mode);
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        };
        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {},
            std::vector<ReliableCombatEventBatch>* outEvents = nullptr) {
            const auto nextWorld = host->environment()->advance(worldState, id<ServerTick>(tick));
            auto step = host->service().prepareNativeTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(cmd), &nextWorld);
            require(bool(step), "Death-hostility tick failed to prepare");
            if (outEvents)
                for (const auto& s : authority.activeSessions())
                    if (auto batch = host->service().projectCombatEvents(
                            authority, s.sessionId(), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get()))
                        outEvents->push_back(std::move(*batch));
            const auto motions = step->playerMotions();
            const auto relocs = step->playerRelocations();
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Death-hostility tick failed to commit");
            worldState = nextWorld;
            for (const auto& motion : motions)
            {
                const size_t idx = motion.player.value() - 1;
                entities[idx] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(
                    entities[idx], id<ServerTick>(tick), motion.root, motion.velocity, motion.mode));
            }
            for (const auto& [pid, dest] : relocs)
            {
                const size_t idx = pid.value() - 1;
                entities[idx] = CanonicalPlayerEntityState(entities[idx].playerId(), entities[idx].entityId(),
                    entities[idx].appearanceId(), dest, LinearVelocity3(0, 0, 0),
                    entities[idx].entityRevision(), *entities[idx].authorityEpoch().next(), id<ServerTick>(tick));
            }
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
            ++tick;
        };
        const auto applySocial = [&](std::span<const InventoryService::PlayerSocialAction> actions) {
            const auto nextWorld = host->environment()->advance(worldState, id<ServerTick>(tick));
            auto& svc = dynamic_cast<InventoryService&>(host->service());
            auto step = svc.prepareNativeTick(authority, id<ServerTick>(tick), 1.f / 30, {}, {}, &nextWorld, {}, actions);
            require(bool(step) && step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Death-hostility social tick failed");
            worldState = nextWorld;
            ++tick;
        };
        const auto makeSwing = [&](uint64_t player, std::optional<ActorId> target,
            std::optional<PlayerId> targetPlayer = std::nullopt) {
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientMeleeAttackCommand cmd{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                target, id<ServerTick>(tick), id<CombatRevision>(tick), id<CombatRevision>(tick),
                MeleeAttackType::Slash, 0.8f, std::nullopt, targetPlayer};
            return ServerCommandProposal(id<SessionId>(player), SessionGeneration::initial(),
                cmd.commandSequence, cmd.commandId, cmd.observedCanonicalRevision,
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                MeleeAttackCommandProposal(cmd));
        };
        const auto decodeSave = [&] {
            const auto img = host->service().inventoryImage();
            return decodeSparseWorldSave(std::span<const char>(reinterpret_cast<const char*>(img.data()), img.size()));
        };
        const auto hasEngagement = [](const auto& p, uint64_t witness) {
            return std::ranges::any_of(p.ai.engagements, [&](const auto& e) { return e.witness == witness; });
        };
        const auto respawnAlice = [&] {
            const auto saveBefore = decodeSave();
            const uint64_t lifeGen = saveBefore.players[0].life.generation;
            const auto* plr = authority.findPlayer(id<PlayerId>(1));
            const uint64_t seq = cmdSeq++;
            ServerCommandProposal prop(id<SessionId>(1), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                PlayerRespawnCommandProposal(PlayerRespawnRequest{lifeGen}));
            auto tx = host->service().preparePlayerRespawn(authority, prop);
            require(bool(tx), "Alice PlayerRespawn request rejected");
            stepTick(std::move(tx));
            const auto saveAfter = decodeSave();
            require(saveAfter.players[0].life.generation == lifeGen + 1 && !saveAfter.players[0].life.respawnTick
                && saveAfter.players[0].stats[8][2] > 0, "Alice did not revive cleanly on respawn");
        };

        const auto liveNpcPos = [&](uint64_t npcId, const std::array<float, 3>& fallback) -> std::array<float, 3> {
            const auto& svc = dynamic_cast<const InventoryService&>(host->service());
            const auto& scene = svc.actorCollisionScene();
            if (scene.actorId() == npcId)
                return scene.snapshot().mPosition;
            for (const auto& nb : scene.neighborSnapshots())
                if (nb.mActor == npcId)
                    return nb.mPosition;
            return fallback;
        };

        // 1. Both Alice and Bob provoke the Seyda Neen Guard; then seed high bounty + crime disposition on Alice.
        stepTick();
        auto provokeGuard = [&](uint64_t playerNum) {
            for (int attempt = 0; attempt < 15; ++attempt)
            {
                if (hasEngagement(decodeSave().players[playerNum - 1], guardSpot.identity)) return;
                const auto gPos = liveNpcPos(guardSpot.identity, guardSpot.pos);
                const float side = playerNum == 1 ? 44.f : -44.f;
                syncPos(playerNum, toTransform(seydaExt, gPos[0] + side, gPos[1], gPos[2] + 4.f));
                stepTick();
                auto tx = host->service().prepareMeleeAttack(authority,
                    makeSwing(playerNum, id<ActorId>(guardSpot.identity)), id<ServerTick>(tick));
                if (tx) stepTick(std::move(tx));
                for (int i = 0; i < 30 && !hasEngagement(decodeSave().players[playerNum - 1], guardSpot.identity); ++i)
                    stepTick();
            }
            require(hasEngagement(decodeSave().players[playerNum - 1], guardSpot.identity),
                "Provoking guard did not register engagement");
        };
        provokeGuard(1);
        provokeGuard(2);
        {
            const std::array<InventoryService::PlayerSocialAction, 2> actions{{
                {id<PlayerId>(1), InventoryService::PlayerSocialAction::Kind::ReportCrime, {}, 5000},
                {id<PlayerId>(1), InventoryService::PlayerSocialAction::Kind::SetCrimeDisposition, {}, -40}
            }};
            applySocial(actions);
        }
        // Keep Alice next to the Guard and move Bob back so the Guard prioritizes Alice while keeping Bob's engagement active.
        {
            const auto gPos = liveNpcPos(guardSpot.identity, guardSpot.pos);
            syncPos(1, toTransform(seydaExt, gPos[0] + 44.f, gPos[1], gPos[2] + 4.f));
            syncPos(2, toTransform(seydaExt, gPos[0] - 600.f, gPos[1], gPos[2] + 8.f));
        }
        {
            const auto preDeath = decodeSave();
            require(hasEngagement(preDeath.players[0], guardSpot.identity)
                && hasEngagement(preDeath.players[1], guardSpot.identity)
                && preDeath.players[0].ai.bounty >= 5000
                && preDeath.players[0].ai.crimeDisposition == -40,
                "Expected pre-death engagements and bounty absent");
        }

        // 2. Let the Guard kill Alice (default clearBountyOnGuardDeath = true).
        for (int i = 0; i < 600 && !decodeSave().players[0].life.respawnTick; ++i)
            stepTick();
        {
            const auto afterGuardDeath = decodeSave();
            require(afterGuardDeath.players[0].life.respawnTick != 0
                && !afterGuardDeath.players[0].life.deaths.empty()
                && afterGuardDeath.players[0].life.deaths.back().killerKind == 2
                && guardIds.contains(afterGuardDeath.players[0].life.deaths.back().killer),
                "Seyda Neen Guard did not kill Alice");
            require(afterGuardDeath.players[0].ai.engagements.empty(),
                "Alice engagements were not cleared on death");
            require(afterGuardDeath.players[0].ai.bounty == 0
                && afterGuardDeath.players[0].ai.crimeDisposition == 0,
                "Guard kill did not clear Alice bounty/crimeDisposition when enabled");
            for (const auto& [cid, blob] : afterGuardDeath.cellBlobs)
            {
                (void)cid;
                const auto cell = decodeSavedCellState(blob);
                for (const auto& npc : cell.npcs)
                    if (const auto* pp = npc.ai.findPlayer(1))
                        require(!pp->alarmed && !pp->pursuing,
                            "Guard kill cleared bounty but left NPC alarmed/pursuing Alice");
            }
            require(hasEngagement(afterGuardDeath.players[1], guardSpot.identity),
                "Co-op isolation broken: Alice death cleared Bob's guard engagement");
        }

        // 3. Respawn Alice next to the Guard: Guard must NOT attack Alice again!
        respawnAlice();
        {
            const auto gPos = liveNpcPos(guardSpot.identity, guardSpot.pos);
            syncPos(1, toTransform(seydaExt, gPos[0] + 44.f, gPos[1], gPos[2] + 4.f));
            syncPos(2, toTransform(seydaExt, gPos[0] - 3000.f, gPos[1], gPos[2] + 8.f));
        }
        const float respawnedHealth = decodeSave().players[0].stats[8][2];
        for (int i = 0; i < 90; ++i)
        {
            std::vector<ReliableCombatEventBatch> events;
            stepTick({}, &events);
            for (const auto& batch : events)
                for (const auto& ev : batch.actorEvents())
                    require(!(ev.attackerActorId.value() == guardSpot.identity && ev.targetPlayerId == id<PlayerId>(1)),
                        "Guard continued attacking Alice after death and respawn");
        }
        require(decodeSave().players[0].stats[8][2] >= respawnedHealth
            && decodeSave().players[0].ai.engagements.empty(),
            "Alice took damage or re-entered engagement with Guard after respawn");

        // 4. Non-guard death (Bob kills Alice in PvP) with clearBountyOnGuardDeath = true:
        //    clears Alice's engagements, preserves Alice's bounty and crimeDisposition!
        {
            const std::array<InventoryService::PlayerSocialAction, 2> actions{{
                {id<PlayerId>(1), InventoryService::PlayerSocialAction::Kind::ReportCrime, {}, 200},
                {id<PlayerId>(1), InventoryService::PlayerSocialAction::Kind::SetCrimeDisposition, {}, -10}
            }};
            applySocial(actions);
        }
        provokeGuard(1);
        const int32_t bountyBeforePvp = decodeSave().players[0].ai.bounty;
        require(bountyBeforePvp >= 200, "Expected Alice bounty before PvP death");
        syncPos(2, toTransform(seydaExt, entities[0].transform().position().x() / 1024.f + 48.f,
            entities[0].transform().position().y() / 1024.f,
            entities[0].transform().position().z() / 1024.f));
        // Move Alice & Bob away from the Guard so Bob delivers the killing blow cleanly.
        syncPos(1, toTransform(seydaExt, guardSpot.pos[0] + 1200.f, guardSpot.pos[1], guardSpot.pos[2] + 8.f));
        syncPos(2, toTransform(seydaExt, guardSpot.pos[0] + 1248.f, guardSpot.pos[1], guardSpot.pos[2] + 8.f));
        for (int round = 0; round < 30 && !decodeSave().players[0].life.respawnTick; ++round)
        {
            auto tx = host->service().prepareMeleeAttack(authority,
                makeSwing(2, std::nullopt, id<PlayerId>(1)), id<ServerTick>(tick));
            if (tx) stepTick(std::move(tx));
            for (int i = 0; i < 25 && !decodeSave().players[0].life.respawnTick; ++i)
                stepTick();
        }
        {
            const auto afterPvpDeath = decodeSave();
            require(afterPvpDeath.players[0].life.respawnTick != 0
                && afterPvpDeath.players[0].life.deaths.back().killerKind == 1
                && afterPvpDeath.players[0].life.deaths.back().killer == 2,
                "Bob did not kill Alice in PvP");
            require(afterPvpDeath.players[0].ai.engagements.empty(),
                "Non-guard death did not clear Alice's provoked guard engagements");
            require(afterPvpDeath.players[0].ai.bounty == bountyBeforePvp
                && afterPvpDeath.players[0].ai.crimeDisposition == -10,
                "Non-guard death unexpectedly cleared Alice's bounty or crimeDisposition");
        }
        respawnAlice();

        // 5. Restart with clearBountyOnGuardDeath = false: Guard kill clears engagements, preserves bounty/crimeDisposition!
        {
            const auto gPos = liveNpcPos(guardSpot.identity, guardSpot.pos);
            syncPos(1, toTransform(seydaExt, gPos[0] + 44.f, gPos[1], gPos[2] + 4.f));
            syncPos(2, toTransform(seydaExt, gPos[0] - 3000.f, gPos[1], gPos[2] + 8.f));
        }
        stepTick();
        const auto savedBytes = std::vector<std::byte>(
            host->service().inventoryImage().begin(), host->service().inventoryImage().end());
        host = std::make_unique<InventoryHost>(
            descriptor, manifest, *registry, *crypto, savedBytes, /*clearBountyOnGuardDeath=*/false);
        host->service().synchronizeCells(authority);
        provokeGuard(1);
        {
            const std::array<InventoryService::PlayerSocialAction, 3> actions{{
                {id<PlayerId>(1), InventoryService::PlayerSocialAction::Kind::ClearBounty, {}, 0},
                {id<PlayerId>(1), InventoryService::PlayerSocialAction::Kind::ReportCrime, {}, 40},
                {id<PlayerId>(1), InventoryService::PlayerSocialAction::Kind::SetCrimeDisposition, {}, -5}
            }};
            applySocial(actions);
        }
        for (int i = 0; i < 600 && !decodeSave().players[0].life.respawnTick; ++i)
            stepTick();
        {
            const auto afterDisabledGuardDeath = decodeSave();
            require(afterDisabledGuardDeath.players[0].life.respawnTick != 0
                && afterDisabledGuardDeath.players[0].life.deaths.back().killerKind == 2
                && guardIds.contains(afterDisabledGuardDeath.players[0].life.deaths.back().killer),
                "Guard did not kill Alice when clearBountyOnGuardDeath=false");
            require(afterDisabledGuardDeath.players[0].ai.engagements.empty(),
                "Alice engagements were not cleared when clearBountyOnGuardDeath=false");
            require(afterDisabledGuardDeath.players[0].ai.bounty == 40
                && afterDisabledGuardDeath.players[0].ai.crimeDisposition == -5,
                "clearBountyOnGuardDeath=false unexpectedly cleared bounty or crimeDisposition");
        }
        // Move both dead Alice and Bob into an interior so Seyda Neen exterior geometry is unloaded;
        // clicking Respawn must still preserve PlayerRespawnRequest across the needsGeometry retry!
        {
            const auto arrilleWire = CellId::interior(id<CellSpaceId>(
                MWWorld::interiorCellSpaceId(ESM::RefId::stringRefId("Seyda Neen, Arrille's Tradehouse"))));
            syncPos(1, toTransform(arrilleWire, -400.f, -350.f, 390.f));
            syncPos(2, toTransform(arrilleWire, -460.f, -350.f, 390.f));
            stepTick();
        }
        respawnAlice();
        require(entities[0].transform().cell() == seydaExt,
            "Cross-cell interior PlayerRespawn did not relocate Alice back to Seyda Neen exterior");
        {
            const auto gPos = liveNpcPos(guardSpot.identity, guardSpot.pos);
            syncPos(1, toTransform(seydaExt, gPos[0] + 44.f, gPos[1], gPos[2] + 4.f));
        }
        const float respawnedHealth2 = decodeSave().players[0].stats[8][2];
        for (int i = 0; i < 60; ++i)
        {
            std::vector<ReliableCombatEventBatch> events;
            stepTick({}, &events);
            for (const auto& batch : events)
                for (const auto& ev : batch.actorEvents())
                    require(!(ev.attackerActorId.value() == guardSpot.identity && ev.targetPlayerId == id<PlayerId>(1)),
                        "Guard kept attacking after respawn with clearBountyOnGuardDeath=false");
        }
        require(decodeSave().players[0].stats[8][2] >= respawnedHealth2,
            "Alice took damage after respawn with clearBountyOnGuardDeath=false");
        std::cout << "PASS exploration-death-hostility-reset: guard kill clears engagements & configurable bounty, "
                  << "preserves co-op peer engagements and non-guard bounties, and stops post-respawn aggro\n";
    }

    void checkGuardArrestJailAi(const std::filesystem::path& scratch,
        const std::filesystem::path& config, const std::filesystem::path& settings)
    {
        if (std::filesystem::exists(scratch)) std::filesystem::remove_all(scratch);
        require(std::filesystem::create_directories(scratch), "Guard-arrest scratch creation failed");
        const auto extCell = [](int32_t x, int32_t y) {
            return CellId::exterior(id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), x, y);
        };
        const auto configArg = config.string();
        const char* loadoutArgs[]{"guard-arrest-jail-ai", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();

        const auto seydaExt = extCell(-2, -9);
        const auto seydaEngine = ESM::RefId::esm3ExteriorCell(-2, -9);
        struct PlacedSpot { uint64_t identity = 0; std::array<float, 3> pos{}; };
        PlacedSpot guardSpot{}, civilianSpot{};
        for (const auto& a : content.placedActors(seydaEngine))
        {
            const auto* npc = store.get<ESM::NPC>().search(a.mRef.mRefID);
            if (!npc) continue;
            if (guardSpot.identity == 0 && npc->mClass == "Guard" && npc->mAiData.mFight < 80
                && !Misc::StringUtils::ciEqual(a.mRef.mRefID.getRefIdString(), "chargen dock guard")
                && !Misc::StringUtils::ciEqual(a.mRef.mRefID.getRefIdString(), "chargen boat guard 1")
                && !Misc::StringUtils::ciEqual(a.mRef.mRefID.getRefIdString(), "chargen boat guard 2"))
                guardSpot = {a.mIdentity, {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}};
            if (civilianSpot.identity == 0 && Misc::StringUtils::ciEqual(a.mRef.mRefID.getRefIdString(), "fargoth"))
                civilianSpot = {a.mIdentity, {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}};
        }
        require(guardSpot.identity != 0 && civilianSpot.identity != 0,
            "Expected Seyda Neen guard and Fargoth placements absent");

        const auto manifest = ContentManifest::createOpenWorld(testContentManifestId(),
            id<CellSpaceId>(MWWorld::DefaultExteriorCellSpaceId), id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();

        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "exterior -2 -9\ndoors auto\ncell exterior:1:-2:-9\nareas auto\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "authored_ai 1\nstories auto\nstarting_items 1\n"
                << "\"gold_001\" 2500 -1\n";
        }

        const auto toTransform = [](CellId cell, float x, float y, float z) {
            const auto zero = Turn32::fromValue(0);
            return Transform(cell,
                Position3(std::llround(double(x) * 1024), std::llround(double(y) * 1024), std::llround(double(z) * 1024)),
                Orientation3(zero, zero, zero));
        };

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        entities.emplace_back(id<PlayerId>(1), id<EntityId>(1), id<AppearanceId>(4),
            toTransform(seydaExt, guardSpot.pos[0] + 190.f, guardSpot.pos[1], guardSpot.pos[2] + 8.f),
            LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
        entities.emplace_back(id<PlayerId>(2), id<EntityId>(2), id<AppearanceId>(4),
            toTransform(seydaExt, guardSpot.pos[0] - 1200.f, guardSpot.pos[1], guardSpot.pos[2] + 8.f),
            LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
        for (uint64_t i : {1, 2})
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 110));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifestId}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(
            descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{}, true);

        const auto catalog = host->characterContent(manifestId, entities[0].transform(), entities[0].transform());
        require(bool(catalog), "Guard-arrest catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : store.get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : store.get<ESM::Class>())
            if (Misc::StringUtils::ciEqual(value.mId.getRefIdString(), "rogue"))
                if (auto cid = characterRecordId(value.mId.getRefIdString()))
                    if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : store.get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "Guard-arrest character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "CitizenBob" : "OutlawAlice"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Guard-arrest chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Guard-arrest character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
            PlayerIdentityRegistry::create(*crypto, storage, records));

        CanonicalWorldTimeState initTime;
        initTime.daysPassed = 1; initTime.day = 16; initTime.month = 7; initTime.year = 427;
        initTime.millisecondsSinceMidnight = 12 * 3600 * 1000;
        auto baseWorld = CanonicalWorldState::create(initTime).value();
        auto worldState = host->environment()->advance(host->environment()->initialize(baseWorld), id<ServerTick>(1));
        uint64_t tick = 2, cmdSeq = 1;
        host->service().synchronizeCells(authority);

        const auto syncPos = [&](uint64_t playerNum, const Transform& dest,
            LocomotionMode mode = LocomotionMode::Walk) {
            const size_t idx = playerNum - 1;
            entities[idx] = CanonicalPlayerEntityState(entities[idx].playerId(), entities[idx].entityId(),
                entities[idx].appearanceId(), dest, LinearVelocity3(0, 0, 0),
                entities[idx].entityRevision(), *entities[idx].authorityEpoch().next(), id<ServerTick>(tick), mode);
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        };
        const auto decodeSave = [&] {
            const auto img = host->service().inventoryImage();
            return decodeSparseWorldSave(std::span<const char>(reinterpret_cast<const char*>(img.data()), img.size()));
        };
        const auto liveNpcPos = [&](uint64_t npcId, const std::array<float, 3>& fallback) -> std::array<float, 3> {
            const auto& svc = dynamic_cast<const InventoryService&>(host->service());
            const auto& scene = svc.actorCollisionScene();
            if (scene.actorId() == npcId) return scene.snapshot().mPosition;
            for (const auto& nb : scene.neighborSnapshots())
                if (nb.mActor == npcId) return nb.mPosition;
            return fallback;
        };
        const auto playerGold = [&](uint64_t playerNum) -> uint32_t {
            const auto proj = host->service().projectInventory(authority, id<SessionId>(playerNum),
                id<ServerTick>(tick), id<CanonicalRevision>(tick));
            if (!proj) return 0;
            uint32_t total = 0;
            for (const auto& bl : proj->playerInventory)
                for (const auto& st : bl.stacks)
                    if (st.prototypeId.value() == MWWorld::inventoryRecordId(ESM::RefId::stringRefId("gold_001")))
                        total += st.count;
            return total;
        };
        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {},
            std::vector<ReliablePersonalDialogue>* outDialogue = nullptr,
            uint64_t dialogueForPlayer = 1,
            std::optional<ServerApp::InventoryInterestDelivery>* outProj = nullptr,
            uint64_t projForPlayer = 1,
            double* outSoloJailHours = nullptr) {
            const auto nextWorld = host->environment()->advance(worldState, id<ServerTick>(tick));
            auto step = host->service().prepareNativeTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(cmd), &nextWorld);
            require(bool(step), "Guard-arrest tick failed to prepare");
            for (const auto& s : sessions)
            {
                auto preCombat = host->service().projectCombat(
                    authority, s.sessionId(), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get());
                require(bool(preCombat), "Guard-arrest pre-commit combat projection failed");
                (void)host->service().projectCombatEvents(
                    authority, s.sessionId(), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get());
            }
            if (outSoloJailHours) *outSoloJailHours = step->soloJailAdvanceHours().value_or(0.0);
            if (outDialogue)
                *outDialogue = host->service().projectPersonalDialogue(
                    authority, id<SessionId>(dialogueForPlayer), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get());
            if (outProj)
                *outProj = host->service().projectInventory(
                    authority, id<SessionId>(projForPlayer), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get());
            const auto relocs = step->playerRelocations();
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Guard-arrest tick failed to commit");
            worldState = nextWorld;
            for (const auto& [pid, dest] : relocs)
            {
                const size_t idx = pid.value() - 1;
                entities[idx] = CanonicalPlayerEntityState(entities[idx].playerId(), entities[idx].entityId(),
                    entities[idx].appearanceId(), dest, LinearVelocity3(0, 0, 0),
                    entities[idx].entityRevision(), *entities[idx].authorityEpoch().next(), id<ServerTick>(tick));
            }
            if (!relocs.empty())
            {
                authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
                host->service().synchronizeCells(authority);
            }
            ++tick;
        };
        const auto applySocial = [&](std::span<const InventoryService::PlayerSocialAction> actions) {
            const auto nextWorld = host->environment()->advance(worldState, id<ServerTick>(tick));
            auto& svc = dynamic_cast<InventoryService&>(host->service());
            auto step = svc.prepareNativeTick(authority, id<ServerTick>(tick), 1.f / 30, {}, {}, &nextWorld, {}, actions);
            require(bool(step) && step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Guard-arrest social tick failed");
            worldState = nextWorld;
            ++tick;
        };
        const auto sendStockDialogue = [&](uint64_t playerNum, uint64_t speaker, uint64_t speakerLife,
            std::string_view topic, int32_t choice,
            std::vector<ReliablePersonalDialogue>* outDialogue = nullptr,
            std::optional<ServerApp::InventoryInterestDelivery>* outProj = nullptr,
            double* outSoloJailHours = nullptr) {
            const auto curViews = host->service().projectPersonalDialogue(
                authority, id<SessionId>(playerNum), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            const auto vIt = std::ranges::find(curViews, StockDialogueStory, &ReliablePersonalDialogue::story);
            require(vIt != curViews.end(), "StockDialogueStory baseline missing");
            const uint64_t seq = cmdSeq++;
            const auto* plr = authority.findPlayer(id<PlayerId>(playerNum));
            ClientDialogueIntent di{id<SessionId>(playerNum), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                DialogueIntent{StockDialogueStory, speaker, speakerLife, vIt->revision, std::string(topic), choice}};
            ServerCommandProposal prop(id<SessionId>(playerNum), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                DialogueIntentCommandProposal{di});
            std::unique_ptr<PreparedNativeInventory> staged;
            require(host->service().appendDialogueIntent(authority, prop, staged, &worldState),
                "Stock dialogue intent rejected");
            stepTick(std::move(staged), outDialogue, playerNum, outProj, playerNum, outSoloJailHours);
        };
        const auto waitForForcedArrest = [&](uint64_t playerNum, const char* stage) -> ReliablePersonalDialogue {
            for (int i = 0; i < 240; ++i)
            {
                std::vector<ReliablePersonalDialogue> views;
                stepTick({}, &views, playerNum);
                for (const auto& v : views)
                    if (v.story == StockDialogueStory && v.forceOpen && v.lockMovement && !v.choices.empty())
                        return v;
            }
            throw std::runtime_error(std::string("Guard did not pursue and force arrest dialogue at stage ") + stage);
        };

        stepTick();
        require(playerGold(1) == 2500 && playerGold(2) == 2500, "Expected starting gold for both players");

        // 1. Guard Pursuit (from ~190 units away) -> Forced Arrest -> Pay Fine.
        {
            const std::array<InventoryService::PlayerSocialAction, 1> actions{{
                {id<PlayerId>(1), InventoryService::PlayerSocialAction::Kind::ReportCrime, {}, 1000}
            }};
            applySocial(actions);
        }
        const auto arrest1 = waitForForcedArrest(1, "pay_fine");
        {
            const auto midSave = decodeSave();
            require(midSave.players[0].ai.activeArrest.has_value()
                && !midSave.players[1].ai.activeArrest.has_value()
                && midSave.players[1].ai.bounty == 0,
                "Active arrest state not isolated to offender Alice");
        }
        const auto payChoice = std::ranges::find_if(arrest1.choices, [](const auto& c) {
            return Misc::StringUtils::ciFind(c.text, "pay") != std::string_view::npos
                || Misc::StringUtils::ciFind(c.text, "fine") != std::string_view::npos;
        });
        require(payChoice != arrest1.choices.end(), "Stock guard arrest greeting missing Pay Fine choice");
        {
            std::vector<ReliablePersonalDialogue> afterPay;
            std::optional<ServerApp::InventoryInterestDelivery> proj;
            sendStockDialogue(1, arrest1.speaker, arrest1.life, StockDialogueGreeting, payChoice->id, &afterPay, &proj);
            const auto afterSave = decodeSave();
            require(afterSave.players[0].ai.bounty == 0
                && !afterSave.players[0].ai.activeArrest.has_value()
                && afterSave.players[0].ai.engagements.empty(),
                "Pay Fine did not clear Alice bounty, activeArrest, and engagements");
            require(playerGold(1) == 1500, "Pay Fine did not deduct 1000 gold from Alice");
            require(proj && proj->selfCrimeState && proj->selfCrimeState->bounty == 0
                && !proj->selfCrimeState->movementLocked,
                "Pay Fine did not project cleared selfCrimeState/unlocked movement");
        }

        // 2. Forced Arrest -> Close Dialogue (@close) -> Resist Arrest (Decision A3: bounty preserved, guard hostile).
        {
            const auto gPos = liveNpcPos(guardSpot.identity, guardSpot.pos);
            syncPos(1, toTransform(seydaExt, gPos[0] + 160.f, gPos[1], gPos[2] + 6.f));
            const std::array<InventoryService::PlayerSocialAction, 1> actions{{
                {id<PlayerId>(1), InventoryService::PlayerSocialAction::Kind::ReportCrime, {}, 1000}
            }};
            applySocial(actions);
        }
        const auto arrest2 = waitForForcedArrest(1, "resist_arrest");
        sendStockDialogue(1, arrest2.speaker, arrest2.life, StockDialogueClose, -1);
        {
            const auto afterResist = decodeSave();
            require(!afterResist.players[0].ai.activeArrest.has_value()
                && afterResist.players[0].ai.bounty == 1000
                && !afterResist.players[0].ai.engagements.empty()
                && afterResist.players[1].ai.engagements.empty(),
                "Closing arrest dialogue did not trigger Resist Arrest while preserving bounty and co-op isolation");
        }
        // Move Alice far away so she does not interrupt Bob's jail test.
        syncPos(1, toTransform(seydaExt, guardSpot.pos[0] + 2200.f, guardSpot.pos[1], guardSpot.pos[2] + 8.f));

        // 3. Co-op Go To Jail (Decision A1: soloJailAdvanceHours == 0 in co-op; prisonmarker teleport; 27-skill progression).
        {
            const auto gPos = liveNpcPos(guardSpot.identity, guardSpot.pos);
            syncPos(2, toTransform(seydaExt, gPos[0] - 160.f, gPos[1], gPos[2] + 6.f));
            const std::array<InventoryService::PlayerSocialAction, 1> actions{{
                {id<PlayerId>(2), InventoryService::PlayerSocialAction::Kind::ReportCrime, {}, 1000}
            }};
            applySocial(actions);
        }
        const auto bobArrest = waitForForcedArrest(2, "coop_jail");
        const auto jailChoice = std::ranges::find_if(bobArrest.choices, [](const auto& c) {
            return Misc::StringUtils::ciFind(c.text, "jail") != std::string_view::npos
                || Misc::StringUtils::ciFind(c.text, "prison") != std::string_view::npos;
        });
        require(jailChoice != bobArrest.choices.end(), "Stock guard arrest greeting missing Go To Jail choice");
        const auto bobBeforeJail = decodeSave().players[1];
        const auto bobPosBeforeJail = entities[1].transform();
        {
            std::vector<ReliablePersonalDialogue> afterJail;
            std::optional<ServerApp::InventoryInterestDelivery> proj;
            double soloHours = 999.0;
            sendStockDialogue(2, bobArrest.speaker, bobArrest.life, StockDialogueGreeting, jailChoice->id,
                &afterJail, &proj, &soloHours);
            require(soloHours == 0.0, "Co-op GoToJail unexpectedly requested shared world clock advance");
            require(entities[1].transform() != bobPosBeforeJail, "GoToJail did not teleport Bob to closest prisonmarker");
            const auto bobAfterJail = decodeSave().players[1];
            require(bobAfterJail.ai.bounty == 0 && !bobAfterJail.ai.activeArrest.has_value(),
                "GoToJail did not clear Bob bounty and activeArrest");
            require(proj && proj->jailServed && proj->jailServed->days == 10 && !proj->jailServed->messages.empty(),
                "GoToJail did not emit 10-day JailServedCue with skill-change messages");
            require(proj->selfAllSkills.has_value(), "GoToJail did not emit 27-skill snapshot");
            bool skillChanged = false;
            for (size_t s = 0; s < 27; ++s)
                if (std::abs(bobAfterJail.stats[11 + s][0] - bobBeforeJail.stats[11 + s][0]) >= 0.5f)
                    skillChanged = true;
            require(skillChanged, "GoToJail 10-day sentence did not modify any player skills");
        }

        // 4. Solo Go To Jail (Decision A1: when solo, soloJailAdvanceHours == days * 24).
        {
            const auto savedSessions = sessions;
            sessions.erase(sessions.begin()); // Only Bob online now (solo).
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            const auto gPos = liveNpcPos(guardSpot.identity, guardSpot.pos);
            syncPos(2, toTransform(seydaExt, gPos[0] - 160.f, gPos[1], gPos[2] + 6.f));
            const std::array<InventoryService::PlayerSocialAction, 1> actions{{
                {id<PlayerId>(2), InventoryService::PlayerSocialAction::Kind::ReportCrime, {}, 1000}
            }};
            applySocial(actions);
            const auto soloArrest = waitForForcedArrest(2, "solo_jail");
            const auto soloJailChoice = std::ranges::find_if(soloArrest.choices, [](const auto& c) {
                return Misc::StringUtils::ciFind(c.text, "jail") != std::string_view::npos
                    || Misc::StringUtils::ciFind(c.text, "prison") != std::string_view::npos;
            });
            require(soloJailChoice != soloArrest.choices.end(), "Solo guard arrest missing Go To Jail choice");
            double soloHours = 0.0;
            sendStockDialogue(2, soloArrest.speaker, soloArrest.life, StockDialogueGreeting, soloJailChoice->id,
                nullptr, nullptr, &soloHours);
            require(std::abs(soloHours - 240.0) < 0.01, "Solo 10-day GoToJail did not return 240 world-clock advance hours");
            sessions = savedSessions;
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        }

        // 5. Persuasion (@persuade) and Pickpocket (@pickpocket_open/@pickpocket_close) on Fargoth.
        {
            const auto fPos = liveNpcPos(civilianSpot.identity, civilianSpot.pos);
            syncPos(2, toTransform(seydaExt, fPos[0] + 48.f, fPos[1], fPos[2] + 6.f));
            stepTick();
            std::vector<ReliablePersonalDialogue> greetViews;
            sendStockDialogue(2, civilianSpot.identity, 1, StockDialogueGreeting, -1, &greetViews);
            const auto gIt = std::ranges::find(greetViews, StockDialogueStory, &ReliablePersonalDialogue::story);
            require(gIt != greetViews.end() && gIt->speakerDisposition.has_value(),
                "Stock greeting did not report live speakerDisposition");
            std::vector<ReliablePersonalDialogue> persViews;
            sendStockDialogue(2, civilianSpot.identity, 1, StockDialoguePersuade, 0 /*Admire*/, &persViews);
            const auto pIt = std::ranges::find(persViews, StockDialogueStory, &ReliablePersonalDialogue::story);
            require(pIt != persViews.end() && !pIt->response.empty() && pIt->speakerDisposition.has_value(),
                "Persuasion Admire did not return ESM response and updated speakerDisposition");
            syncPos(2, toTransform(seydaExt, fPos[0] + 48.f, fPos[1], fPos[2] + 6.f), LocomotionMode::Sneak);
            std::optional<ServerApp::InventoryInterestDelivery> ppProj;
            sendStockDialogue(2, civilianSpot.identity, 1, StockDialoguePickpocketOpen, -1, nullptr, &ppProj);
            require(ppProj && ppProj->pickpocketSession.has_value()
                && ppProj->pickpocketSession->actorId == civilianSpot.identity,
                "Pickpocket open did not emit PickpocketSessionCue");
            if (ppProj->pickpocketSession->open)
                sendStockDialogue(2, civilianSpot.identity, 1, StockDialoguePickpocketClose, -1);
            else
                require(decodeSave().players[1].ai.bounty > 0, "Detected pickpocket did not report bounty");
        }

        // 6. TS3WLD01 v2 Restart Recovery: ActorAiState and Player crime state survive restart cleanly.
        {
            const auto beforeRestart = decodeSave();
            require(beforeRestart.players[0].ai.bounty == 1000, "Expected Alice bounty before restart");
            bool foundInitializedNpcAi = false;
            for (const auto& [cid, blob] : beforeRestart.cellBlobs)
            {
                (void)cid;
                const auto cell = decodeSavedCellState(blob);
                for (const auto& npc : cell.npcs)
                    if (npc.ai.settingsInitialized)
                        foundInitializedNpcAi = true;
            }
            require(foundInitializedNpcAi, "TS3WLD01 v2 save did not capture ActorAiState");
            const auto bytes = std::vector<std::byte>(
                host->service().inventoryImage().begin(), host->service().inventoryImage().end());
            host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, bytes, true);
            host->service().synchronizeCells(authority);
            stepTick();
            const auto afterRestart = decodeSave();
            require(afterRestart.players[0].ai.bounty == 1000
                && !afterRestart.players[0].ai.engagements.empty(),
                "TS3WLD01 v2 restart lost player bounty or guard engagements");
        }
        std::cout << "PASS exploration-guard-arrest-jail-ai: guard pursuit, forced arrest, PayFine, ResistArrest (A3), "
                  << "co-op vs solo GoToJail (A1), prisonmarker teleport, 27-skill progression, persuasion, pickpocket, and TS3WLD01 v2 restart\n";
    }
}

namespace TES3MP::Native::Testing
{
    const std::filesystem::path& integrationConfigDir();
    std::filesystem::path integrationSettingsFile();
    std::filesystem::path freshIntegrationScratch(std::string_view tag);
}

namespace
{
    template <class Fn>
    void runExplorationCase(std::string_view tag, Fn&& fn)
    {
        const auto scratch = TES3MP::Native::Testing::freshIntegrationScratch(tag);
        struct Cleanup
        {
            std::filesystem::path dir;
            ~Cleanup()
            {
                std::error_code ignored;
                std::filesystem::remove_all(dir, ignored);
            }
        } cleanup{ scratch };
        fn(scratch, TES3MP::Native::Testing::integrationConfigDir(),
            TES3MP::Native::Testing::integrationSettingsFile());
    }
}

TES3MP_TEST_CASE("native.integration.exploration.open_world")
{
    runExplorationCase("open-world", checkOpenWorldSparsePersistence);
}
TES3MP_TEST_CASE("native.integration.exploration.open_world_east")
{
    runExplorationCase("open-world-east", checkOpenWorldEastTransition);
}
TES3MP_TEST_CASE("native.integration.exploration.open_world_m6")
{
    runExplorationCase("open-world-m6", checkOpenWorldM6);
}
TES3MP_TEST_CASE("native.integration.exploration.combat_swings")
{
    runExplorationCase("combat-swings", checkCombatSwings);
}
TES3MP_TEST_CASE("native.integration.exploration.summon_spells")
{
    runExplorationCase("summon-spells", checkSummonSpells);
}
TES3MP_TEST_CASE("native.integration.exploration.dynamic_player_enrollment")
{
    runExplorationCase("dynamic-player-enrollment", checkDynamicPlayerEnrollment);
}
TES3MP_TEST_CASE("native.integration.exploration.death_hostility_reset")
{
    runExplorationCase("death-hostility-reset", checkDeathHostilityReset);
}
TES3MP_TEST_CASE("native.integration.exploration.guard_arrest_jail_ai")
{
    runExplorationCase("guard-arrest-jail-ai", checkGuardArrestJailAi);
}
