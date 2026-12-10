#include "inventory_host.hpp"
#include "inventory_service.hpp"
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

    void check(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        require(std::filesystem::create_directory(scratch), "Exploration scratch already exists");
        const auto cell = [](int x) { return CellId::exterior(id<CellSpaceId>(1), x, 100); };
        const auto engine = [](int x) { return ESM::RefId::esm3ExteriorCell(x, 100); };
        std::vector<CellId> cells;
        for (int x = -2; x <= 9; ++x) cells.push_back(cell(x));
        cells.push_back(cell(20));
        const std::array spaces{CellSpaceDeclaration{id<CellSpaceId>(1), CellSpaceKind::Exterior}};
        const auto manifest = ContentManifest::create(testContentManifestId(), spaces, cells,
            id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes()) out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"region_actor\"\nloot 1 0\n";
            for (size_t i = 0; i < cells.size(); ++i)
            {
                out << "exterior " << cells[i].asExterior()->gridX() << " 100\n";
                if (!i) out << "doors auto\n";
                out << "cell exterior:1:" << cells[i].asExterior()->gridX() << ":100\n";
                if (!i) out << "areas " << cells.size() << '\n';
            }
            out << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "starting_items 1\n\"iron shortsword\" 1 16\n";
        }
        const auto transform = [&](int x, int offset) {
            const auto zero = Turn32::fromValue(0);
            return Transform(cell(x), Position3((int64_t(x)*8192+offset)*1024,
                (100*8192+1000)*1024ll, 257*1024), Orientation3(zero, zero, zero));
        };
        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), transform(3, int(i)*100),
                LinearVelocity3(0,0,0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Credential crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i));
            records.push_back({{id<PlayerId>(i),id<EntityId>(i),id<AppearanceId>(4),manifest.id()}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        InventoryHost host(descriptor, manifest, *freshRegistry, *crypto, {});
        auto& service = host.service();
        auto& native = dynamic_cast<InventoryService&>(service);

        const auto configArg = config.string();
        const char* loadoutArgs[]{"exploration", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto catalog = host.characterContent(manifest.id(), transform(3, 100), transform(3, 100));
        require(bool(catalog), "Exploration character catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : content.store().get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : content.store().get<ESM::Class>())
            if (auto cid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : content.store().get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "Exploration character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "ExplorerB" : "ExplorerA"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Exploration character creation failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = service.prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Exploration character installation failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));

        CanonicalWorldTimeState time; time.daysPassed = 42; time.day = 1; time.year = 427;
        const auto world = CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
            QuestJournalCatalog::create(manifestId, {}, {}).value(), FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
        uint64_t tick = 2;
        const auto occupy = [&](int a, int b, bool online = true) {
            for (size_t i = 0; i < entities.size(); ++i)
                entities[i] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(entities[i], id<ServerTick>(tick),
                    transform(i ? b : a, int(i+1)), LinearVelocity3(0,0,0)));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities,
                online ? std::span<const CanonicalSessionProgress>(sessions) : std::span<const CanonicalSessionProgress>{}));
            service.synchronizeCells(authority);
        };
        const auto baseline = [&](uint64_t player) {
            return service.projectInventory(authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
        };
        occupy(3, 3);
        const auto first = native.actorCollisionScene().forCell(engine(2)).actorId();
        const auto near = baseline(1);
        const auto combat = service.projectCombat(authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
        require(near && near->equipment && near->equipment->motions.size() == 2 && combat && combat->actors().size() == 2,
            "Adjacent cell omitted actor movement/combat visibility");
        const auto identity = near->equipment->motions.front().placement;
        const auto initial = image(service);
        const auto inventory = near->playerInventory;
        const auto terrain = native.actorCollisionScene().terrainCount();
        require(terrain < cells.size(), "Occupied neighborhood retained all bound terrain");
        {
            auto solo = std::get<CanonicalServerState>(createCanonicalServerState(entities,
                std::span<const CanonicalSessionProgress>(sessions).first(1)));
            InventoryHost single(descriptor, manifest, *registry, *crypto, initial);
            single.service().synchronizeCells(solo);
            std::vector<std::byte> oneImage, twoImage;
            const auto stage = [&](auto& owner, const auto& state, auto& output) {
                auto next = owner.prepareNativeTick(state, id<ServerTick>(tick), 1.f/30, {}, &world);
                require(next && next->commit([&](auto bytes) {
                    output.assign(bytes.begin(), bytes.end());
                    return CanonicalDurabilityResult::Rejected;
                }) == CanonicalDurabilityResult::Rejected, "Demand comparison did not stage a tick");
            };
            stage(single.service(), solo, oneImage);
            stage(service, authority, twoImage);
            const auto one = readActorCampaign({reinterpret_cast<const char*>(oneImage.data()), oneImage.size()});
            const auto two = readActorCampaign({reinterpret_cast<const char*>(twoImage.data()), twoImage.size()});
            require(std::ranges::equal(one.actor, two.actor) && image(service) == initial,
                "Overlapping player demand added an actor simulation step or leaked preparation");
        }
        const auto swing = [&](auto& owner) {
            const auto view = owner.projectCombat(authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            const auto target = std::ranges::find(view->actors(), id<ActorId>(first), &ActorCombatSnapshot::actorId);
            require(target != view->actors().end(), "Cross-cell melee target omitted");
            const auto* player = authority.findPlayer(id<PlayerId>(1));
            ClientMeleeAttackCommand attack{id<SessionId>(1), SessionGeneration::initial(), CommandSequence::initial(),
                id<CommandId>(2), id<CanonicalRevision>(tick), id<ActorId>(first), id<ServerTick>(tick),
                view->selfCombatRevision(), target->combatRevision, MeleeAttackType::Chop, 1.f};
            ServerCommandProposal request(id<SessionId>(1), SessionGeneration::initial(), CommandSequence::initial(),
                id<CommandId>(2), id<CanonicalRevision>(tick),
                EntityPrecondition(player->entityId(), player->entityRevision(), player->authorityEpoch()), MeleeAttackCommandProposal(attack));
            auto command = owner.prepareMeleeAttack(authority, request, id<ServerTick>(tick));
            require(bool(command), "Adjacent-cell melee intent rejected");
            return command;
        };
        auto pending = service.prepareNativeTick(authority, id<ServerTick>(tick), 1.f/30, swing(service), &world);
        require(pending && pending->commit([](auto) { return CanonicalDurabilityResult::Rejected; }) == CanonicalDurabilityResult::Rejected
            && image(service) == initial, "Rejected exploration tick mutated canonical state");
        require(pending->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
            "Exploration retry failed");
        auto committed = image(service);
        InventoryHost replay(descriptor, manifest, *registry, *crypto, initial);
        replay.service().synchronizeCells(authority);
        auto once = replay.service().prepareNativeTick(authority, id<ServerTick>(tick), 1.f/30, swing(replay.service()), &world);
        require(once && once->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
            && image(replay.service()) == committed, "Retry diverged from one independently committed tick");
        for (unsigned step = 0; step < 40; ++step)
        {
            ++tick;
            for (auto* owner : {&service, &replay.service()})
            {
                auto next = owner->prepareNativeTick(authority, id<ServerTick>(tick), 1.f/30, {}, &world);
                require(next && next->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                    "Cross-cell swing continuation failed");
            }
            require(image(service) == image(replay.service()), "Cross-cell hit replay duplicated or diverged");
        }
        committed = image(service);
        const auto outcome = readActorCampaign({reinterpret_cast<const char*>(committed.data()), committed.size()});
        require(outcome.combat && outcome.combat->actors[2][8][2] < 1000,
            "Accepted adjacent-cell swing did not commit damage");
        ++tick; occupy(3, 20);
        require(baseline(1)->equipment->motions.size() == 2 && baseline(2)->equipment->motions.size() == 1,
            "Separated areas leaked or lost actors");
        require(image(service) == committed, "Separating players changed durable state");
        const auto frozen = native.actorCollisionScene().forActor(first).selectedImage();
        ++tick; occupy(9, 20);
        auto quiet = service.prepareNativeTick(authority, id<ServerTick>(tick), 1.f/30, {}, &world);
        require(quiet && quiet->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
            && native.actorCollisionScene().forActor(first).selectedImage() == frozen, "Unused area advanced an actor");
        const auto saved = image(service);
        ++tick; occupy(9, 20, false);
        require(native.activeActorCollisionBodies() == 0 && image(service) == saved, "Disconnect failed to release resources or changed state");
        InventoryHost restarted(descriptor, manifest, *registry, *crypto, saved);
        require(image(restarted.service()) == saved, "Restart changed exploration lives/inventories/outcomes");
        ++tick; occupy(3, 3);
        restarted.service().synchronizeCells(authority);
        require(image(service) == saved && image(restarted.service()) == saved
            && baseline(1)->equipment->motions.front().placement == identity, "Regroup/reentry duplicated or reset actors");
        require(std::ranges::equal(baseline(1)->playerInventory.front().stacks, inventory.front().stacks,
            [](const auto& a, const auto& b) { return a.stackId == b.stackId && a.prototypeId == b.prototypeId && a.count == b.count; }),
            "Exploration duplicated or replaced inventory items");
        std::cout << "PASS exploration-host: synthetic adjacent combat/visibility, split/regroup, resource release, one writer, rollback/retry, unload/reconnect/restart\n";
    }

    void checkThreePlayers(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        require(std::filesystem::create_directory(scratch), "Three-player scratch already exists");
        const auto cell = [](int x) { return CellId::exterior(id<CellSpaceId>(1), x, 100); };
        const auto engine = [](int x) { return ESM::RefId::esm3ExteriorCell(x, 100); };
        std::vector<CellId> cells;
        for (int x = -2; x <= 9; ++x) cells.push_back(cell(x));
        cells.push_back(cell(20));
        const std::array spaces{CellSpaceDeclaration{id<CellSpaceId>(1), CellSpaceKind::Exterior}};
        const auto manifest = ContentManifest::create(testContentManifestId(), spaces, cells,
            id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes()) out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"region_actor\"\nloot 1 0\n";
            for (size_t i = 0; i < cells.size(); ++i)
            {
                out << "exterior " << cells[i].asExterior()->gridX() << " 100\n";
                if (!i) out << "doors auto\n";
                out << "cell exterior:1:" << cells[i].asExterior()->gridX() << ":100\n";
                if (!i) out << "areas " << cells.size() << '\n';
            }
            out << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "starting_items 1\n\"iron shortsword\" 1 16\n";
        }
        const auto transform = [&](int x, int offset) {
            const auto zero = Turn32::fromValue(0);
            return Transform(cell(x), Position3((int64_t(x)*8192+offset)*1024,
                (100*8192+1000)*1024ll, 257*1024), Orientation3(zero, zero, zero));
        };
        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2, 3})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), transform(3, int(i)*100),
                LinearVelocity3(0,0,0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Credential crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2, 3})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i));
            records.push_back({{id<PlayerId>(i),id<EntityId>(i),id<AppearanceId>(4),manifest.id()}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        InventoryHost host(descriptor, manifest, *freshRegistry, *crypto, {});
        auto& service = host.service();
        auto& native = dynamic_cast<InventoryService&>(service);

        const auto configArg = config.string();
        const char* loadoutArgs[]{"exploration3", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto catalog = host.characterContent(manifest.id(), transform(3, 100), transform(3, 100));
        require(bool(catalog), "Three-player character catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : content.store().get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : content.store().get<ESM::Class>())
            if (auto cid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : content.store().get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "Three-player character choices unavailable");
        const std::array<const char*, 3> names{"ExplorerA", "ExplorerB", "ExplorerC"};
        for (size_t i = 0; i < 3; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{names[i]},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Three-player character creation failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = service.prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Three-player character installation failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        require(native.characterBinding().mPlayers.size() == 3, "Three-player binding did not bind 3 players");

        CanonicalWorldTimeState time; time.daysPassed = 42; time.day = 1; time.year = 427;
        const auto world = CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
            QuestJournalCatalog::create(manifestId, {}, {}).value(), FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
        uint64_t tick = 2;
        const auto occupy = [&](std::array<int, 3> xs, bool online = true) {
            for (size_t i = 0; i < entities.size(); ++i)
                entities[i] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(entities[i], id<ServerTick>(tick),
                    transform(xs[i], int(i + 1) * 2), LinearVelocity3(0,0,0)));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities,
                online ? std::span<const CanonicalSessionProgress>(sessions) : std::span<const CanonicalSessionProgress>{}));
            service.synchronizeCells(authority);
        };
        const auto baseline = [&](uint64_t player) {
            return service.projectInventory(authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
        };
        occupy({3, 3, 3});
        for (uint64_t p : {1, 2, 3})
        {
            const auto inv = baseline(p);
            const auto combat = service.projectCombat(authority, id<SessionId>(p), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(inv && inv->equipment && inv->equipment->members.size() == 3
                && inv->equipment->appearances.size() == 3 && inv->playerInventory.front().stacks.size() == 1,
                "Three-player inventory/appearance projection omitted a player");
            require(combat && combat->players().size() == 2 && combat->actors().size() == 2,
                "Three-player combat projection omitted peer players or actors");
        }
        // Player 3 swings at the adjacent-cell actor, verifying NPC slot = playerCount (3).
        const auto first = native.actorCollisionScene().forCell(engine(2)).actorId();
        {
            const auto view = service.projectCombat(authority, id<SessionId>(3), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            const auto target = std::ranges::find(view->actors(), id<ActorId>(first), &ActorCombatSnapshot::actorId);
            require(target != view->actors().end(), "Three-player melee target omitted for player 3");
            const auto* player3 = authority.findPlayer(id<PlayerId>(3));
            ClientMeleeAttackCommand attack{id<SessionId>(3), SessionGeneration::initial(), CommandSequence::initial(),
                id<CommandId>(2), id<CanonicalRevision>(tick), id<ActorId>(first), id<ServerTick>(tick),
                view->selfCombatRevision(), target->combatRevision, MeleeAttackType::Chop, 1.f};
            ServerCommandProposal request(id<SessionId>(3), SessionGeneration::initial(), CommandSequence::initial(),
                id<CommandId>(2), id<CanonicalRevision>(tick),
                EntityPrecondition(player3->entityId(), player3->entityRevision(), player3->authorityEpoch()), MeleeAttackCommandProposal(attack));
            auto command = service.prepareMeleeAttack(authority, request, id<ServerTick>(tick));
            require(bool(command), "Player 3 melee intent rejected");
            auto pending = service.prepareNativeTick(authority, id<ServerTick>(tick), 1.f/30, std::move(command), &world);
            require(pending && pending->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                "Player 3 melee tick failed");
        }
        for (unsigned step = 0; step < 40; ++step)
        {
            ++tick;
            auto next = service.prepareNativeTick(authority, id<ServerTick>(tick), 1.f/30, {}, &world);
            require(next && next->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                "Three-player melee continuation failed");
        }
        const auto committed = image(service);
        const auto outcome = readActorCampaign({reinterpret_cast<const char*>(committed.data()), committed.size()});
        require(outcome.combat && outcome.combat->playerCount() == 3 && outcome.combat->actors.size() >= 4
            && outcome.combat->actors[3][8][2] < 1000,
            "Player 3 swing did not commit damage to NPC slot 3");
        // Separate player 3 to cell 20, player 2 to cell 9, player 1 stays at cell 3.
        ++tick; occupy({3, 9, 20});
        const auto c1 = service.projectCombat(authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
        const auto c2 = service.projectCombat(authority, id<SessionId>(2), id<ServerTick>(tick), id<CanonicalRevision>(tick));
        const auto c3 = service.projectCombat(authority, id<SessionId>(3), id<ServerTick>(tick), id<CanonicalRevision>(tick));
        require(c1 && c2 && c3 && c1->players().empty() && c2->players().empty() && c3->players().empty(),
            "Three-way separated players leaked peer combat visibility");
        require(baseline(1)->equipment->motions.size() == 2 && baseline(3)->equipment->motions.size() == 1,
            "Three-way split lost or leaked actor motion visibility");
        // Disconnect all 3, verify unload & restart recovery.
        const auto saved = image(service);
        ++tick; occupy({3, 9, 20}, false);
        require(native.activeActorCollisionBodies() == 0 && image(service) == saved,
            "Three-player disconnect did not unload cleanly");
        InventoryHost restarted(descriptor, manifest, *registry, *crypto, saved);
        require(image(restarted.service()) == saved, "Three-player restart changed durable image");
        ++tick; occupy({3, 3, 3});
        restarted.service().synchronizeCells(authority);
        require(image(restarted.service()) == saved
            && restarted.service().projectCombat(authority, id<SessionId>(3), id<ServerTick>(tick), id<CanonicalRevision>(tick))->players().size() == 2,
            "Three-player restart/regroup lost player visibility or mutated durable state");
        std::cout << "PASS exploration-host-3p: 3-player players-auto, chargen, visibility, player-3 melee, 3-way split, unload/restart\n";
    }

    void checkWorldScaleResidency(const std::filesystem::path& scratch, const std::filesystem::path& baseConfig,
        const std::filesystem::path& settings)
    {
        // Prove Slice 2 scale & on-demand residency end-to-end:
        // - 300 exterior cells (> old 256 cell cap)
        // - 48 placed NPCs (> old 37 actor cap)
        // - 8 personal stories x 3 players = 24 instances (> old 16 instance cap)
        // - On-demand cell geometry residency (loaded terrains strictly bounded by active player neighborhoods)
        // - Dynamic cell load/evict on movement, disconnect unload, and save/restart recovery.
        require(std::filesystem::create_directories(scratch / "openmw"), "ScaleWorld scratch already exists");
        std::filesystem::copy_file(baseConfig / "openmw.cfg", scratch / "openmw/openmw.cfg");
        const auto cfgPath = (scratch / "openmw").string();
        const char* baseArgs[]{"scale-world", "--config", baseConfig.string().c_str()};
        const auto baseConfigStr = baseConfig.string();
        baseArgs[2] = baseConfigStr.c_str();
        Loadout base(readLoadoutOptions(3, baseArgs));

        constexpr int GridW = 20, GridH = 15; // 300 exterior cells
        constexpr int BaseY = 200;
        constexpr size_t StoryCount = 8; // x 3 players = 24 personal-script instances
        constexpr size_t ActorCount = 48; // > 37 old cap
        const auto cell = [](int x, int y) { return CellId::exterior(id<CellSpaceId>(1), x, y); };
        const auto engine = [](int x, int y) { return ESM::RefId::esm3ExteriorCell(x, y); };

        {
            auto baseNpc = *base.store().get<ESM::NPC>().find(ESM::RefId::stringRefId("region_actor"));
            std::ofstream stream(scratch / "ScaleWorld.esp", std::ios::binary);
            ESM::ESMWriter out;
            out.setVersion();
            out.setFormatVersion(ESM::DefaultFormatVersion);
            out.setType(0);
            out.addMaster("Morrowind.esm", 0);
            out.addMaster("Regions.esp", 0);
            out.save(stream);

            for (size_t s = 0; s < StoryCount; ++s)
            {
                const std::string scriptName = "scale_story_sc_" + std::to_string(s + 1);
                const std::string globalName = "scale_story_gl_" + std::to_string(s + 1);
                const std::string topicName = "scale_story_tp_" + std::to_string(s + 1);
                const std::string npcName = "scale_story_npc_" + std::to_string(s + 1);

                ESM::Global glob; glob.blank();
                glob.mId = ESM::RefId::stringRefId(globalName);
                glob.mValue.setType(ESM::VT_Short);
                glob.mValue.setInteger(0);
                out.startRecord(ESM::Global::sRecordId, 0); glob.save(out); out.endRecord(ESM::Global::sRecordId);

                ESM::Script sc; sc.blank();
                sc.mId = ESM::RefId::stringRefId(scriptName);
                sc.mScriptText = "begin " + scriptName + "\nlong ticks\nset ticks to ticks + 1\nset "
                    + globalName + " to " + globalName + " + 1\nend " + scriptName;
                out.startRecord(ESM::Script::sRecordId, 0); sc.save(out); out.endRecord(ESM::Script::sRecordId);

                ESM::Dialogue dial; dial.blank();
                dial.mId = ESM::RefId::stringRefId(topicName);
                dial.mStringId = topicName;
                dial.mType = ESM::Dialogue::Topic;
                out.startRecord(ESM::Dialogue::sRecordId, 0); dial.save(out); out.endRecord(ESM::Dialogue::sRecordId);

                auto storyNpc = baseNpc;
                storyNpc.mId = ESM::RefId::stringRefId(npcName);
                storyNpc.mScript = sc.mId;
                out.startRecord(ESM::NPC::sRecordId, 0); storyNpc.save(out); out.endRecord(ESM::NPC::sRecordId);
            }

            const auto regionId = base.store().get<ESM::Region>().begin()->mId;
            unsigned nextRef = 1;
            size_t placedActors = 0;
            for (int dy = 0; dy < GridH; ++dy)
            {
                for (int dx = 0; dx < GridW; ++dx)
                {
                    const int x = dx, y = BaseY + dy;
                    ESM::Cell c; c.blank();
                    c.mRegion = regionId;
                    c.mData.mX = x; c.mData.mY = y;
                    c.updateId();
                    out.startRecord(ESM::Cell::sRecordId, 0); c.save(out);
                    // Spread 48 NPCs cleanly across distinct cells (row stride 3 -> 16 per 5 rows = 48 actors).
                    if (placedActors < ActorCount && ((dx + dy * GridW) % 6 == 1))
                    {
                        ESM::CellRef ref; ref.blank();
                        ref.mRefNum = {nextRef++, 0};
                        ref.mRefID = placedActors < StoryCount
                            ? ESM::RefId::stringRefId("scale_story_npc_" + std::to_string(placedActors + 1))
                            : ESM::RefId::stringRefId("region_actor");
                        ref.mPos = {{float(x) * 8192.f + 4096.f, float(y) * 8192.f + 4096.f, 257.f}, {0, 0, 0}};
                        ref.save(out);
                        ++placedActors;
                    }
                    out.endRecord(ESM::Cell::sRecordId);

                    ESM::Land land; land.blank();
                    land.mX = x; land.mY = y;
                    land.mFlags = ESM::Land::Flag_HeightsNormals;
                    land.add(ESM::Land::DATA_VHGT);
                    land.mLandData->mHeights.fill(256.f);
                    land.mLandData->mMinHeight = land.mLandData->mMaxHeight = 256.f;
                    out.startRecord(ESM::Land::sRecordId, 0); land.save(out); out.endRecord(ESM::Land::sRecordId);
                }
            }
            require(placedActors == ActorCount, "ScaleWorld actor count mismatch");
            out.close();

            std::ofstream cfg(scratch / "openmw/openmw.cfg", std::ios::app);
            cfg << "\ndata=" << std::quoted(scratch.generic_string()) << "\ncontent=ScaleWorld.esp\n";
        }

        std::vector<CellId> cells;
        cells.reserve(size_t(GridW) * GridH);
        for (int dy = 0; dy < GridH; ++dy)
            for (int dx = 0; dx < GridW; ++dx)
                cells.push_back(cell(dx, BaseY + dy));
        require(cells.size() == 300, "ScaleWorld expected 300 cells");

        const std::array spaces{CellSpaceDeclaration{id<CellSpaceId>(1), CellSpaceKind::Exterior}};
        const auto manifest = ContentManifest::create(testContentManifestId(), spaces, cells,
            id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes()) out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted((scratch / "openmw").string())
                << "\nplayers auto\nactors \"region_actor\"\nloot 1 0\n";
            for (size_t i = 0; i < cells.size(); ++i)
            {
                const auto* ext = cells[i].asExterior();
                out << "exterior " << ext->gridX() << ' ' << ext->gridY() << '\n';
                if (!i) out << "doors auto\n";
                out << "cell exterior:1:" << ext->gridX() << ':' << ext->gridY() << '\n';
                if (!i) out << "areas " << cells.size() << '\n';
            }
            out << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "authored_ai 1\n"
                << "starting_items 1\n\"iron shortsword\" 1 16\n"
                << "personal_scripts " << StoryCount << '\n';
            for (size_t s = 0; s < StoryCount; ++s)
            {
                const auto n = std::to_string(s + 1);
                out << "story " << (s + 1) << " scripts 1 script \"scale_story_sc_" << n
                    << "\" running 1 globals 1 \"scale_story_gl_" << n
                    << "\" dialogues 1 \"scale_story_tp_" << n << "\"\n";
            }
        }

        const auto transform = [&](int x, int y, int offset) {
            const auto zero = Turn32::fromValue(0);
            return Transform(cell(x, y), Position3((int64_t(x) * 8192 + 4000 + offset) * 1024,
                (int64_t(y) * 8192 + 4000) * 1024, 257 * 1024), Orientation3(zero, zero, zero));
        };
        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2, 3})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), transform(1, BaseY, int(i) * 80),
                LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Credential crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2, 3})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 20));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifest.id()}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        InventoryHost host(descriptor, manifest, *freshRegistry, *crypto, {});
        auto& service = host.service();
        auto& native = dynamic_cast<InventoryService&>(service);

        // Verify startup loaded ZERO unoccupied terrain heightfields and bound all 48 actors!
        require(native.actorCollisionScene().terrainCount() == 0,
            "On-demand startup eagerly allocated terrain for unoccupied cells");
        require(native.actorCollisionScene().neighborSnapshots().size() == ActorCount - 1,
            "ScaleWorld did not bind all 48 actors");

        const auto catalog = host.characterContent(manifest.id(), transform(1, BaseY, 80), transform(1, BaseY, 80));
        require(bool(catalog), "ScaleWorld character catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : base.store().get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : base.store().get<ESM::Class>())
            if (auto cid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : base.store().get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "ScaleWorld character choices unavailable");
        for (size_t i = 0; i < 3; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{"Scaler" + std::to_string(i + 1)},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "ScaleWorld chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = service.prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "ScaleWorld character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));

        CanonicalWorldTimeState time; time.daysPassed = 42; time.day = 1; time.year = 427;
        const auto world = CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
            QuestJournalCatalog::create(manifestId, {}, {}).value(), FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
        uint64_t tick = 2;
        const auto occupy = [&](std::array<std::pair<int, int>, 3> coords, bool online = true) {
            for (size_t i = 0; i < 3; ++i)
                entities[i] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(entities[i], id<ServerTick>(tick),
                    transform(coords[i].first, coords[i].second, int(i + 1) * 80), LinearVelocity3(0, 0, 0)));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities,
                online ? std::span<const CanonicalSessionProgress>(sessions) : std::span<const CanonicalSessionProgress>{}));
            service.synchronizeCells(authority);
        };

        // Place 3 players in 3 distant corners of the 300-cell world.
        // Each player's 3x3 visible neighborhood activates a 5x5 geometry ring (<= 25 cells/player, <= 75 total << 300).
        occupy({{{1, BaseY + 1}, {10, BaseY + 7}, {18, BaseY + 13}}});
        const auto loadedTerrain = native.actorCollisionScene().terrainCount();
        require(loadedTerrain > 0 && loadedTerrain <= 75,
            "On-demand residency loaded more than 3 active 5x5 geometry neighborhoods");

        // Tick once so actors in active neighborhoods step and all 24 personal-script instances execute.
        auto step1 = service.prepareNativeTick(authority, id<ServerTick>(tick), 1.f / 30, {}, &world);
        require(step1 && step1->commit([](auto) { return CanonicalDurabilityResult::Committed; })
            == CanonicalDurabilityResult::Committed, "ScaleWorld first tick failed");
        const auto afterTick1 = image(service);
        const auto decoded = readActorCampaign({reinterpret_cast<const char*>(afterTick1.data()), afterTick1.size()});
        require(!decoded.personalScripts.empty() && decoded.combat && decoded.combat->npcPlacements.size() == ActorCount,
            "ScaleWorld durable image omitted 48 actors or 24 personal-script instances");

        // Move Player 1 across the map to test eviction + loading of a new neighborhood (preserving frozen witnesses).
        ++tick;
        occupy({{{1, BaseY + 12}, {10, BaseY + 7}, {18, BaseY + 13}}});
        const auto relocatedTerrain = native.actorCollisionScene().terrainCount();
        require(relocatedTerrain > 0 && relocatedTerrain <= 85,
            "Cell eviction left excessive terrain resident after player relocation");
        auto step2 = service.prepareNativeTick(authority, id<ServerTick>(tick), 1.f / 30, {}, &world);
        require(step2 && step2->commit([](auto) { return CanonicalDurabilityResult::Committed; })
            == CanonicalDurabilityResult::Committed, "ScaleWorld post-relocation tick failed");

        // Disconnect all 3 players -> unload all collision geometry cleanly.
        const auto saved = image(service);
        ++tick;
        occupy({{{1, BaseY + 12}, {10, BaseY + 7}, {18, BaseY + 13}}}, false);
        require(native.activeActorCollisionBodies() == 0 && image(service) == saved,
            "ScaleWorld disconnect failed to release collision resources");

        // Restart fresh InventoryHost from saved durable state -> verify exact recovery & bounded residency!
        InventoryHost restarted(descriptor, manifest, *registry, *crypto, saved);
        require(image(restarted.service()) == saved, "ScaleWorld restart altered durable state");
        auto& restartedNative = dynamic_cast<InventoryService&>(restarted.service());
        require(restartedNative.actorCollisionScene().terrainCount() <= 16,
            "ScaleWorld restart eagerly loaded full 300-cell terrain");
        ++tick;
        occupy({{{1, BaseY + 12}, {10, BaseY + 7}, {18, BaseY + 13}}}, true);
        restarted.service().synchronizeCells(authority);
        require(image(restarted.service()) == saved
            && restartedNative.actorCollisionScene().terrainCount() <= 85,
            "ScaleWorld restart reconnect lost state or exceeded terrain residency bound");
        std::cout << "PASS exploration-host-scale: 300 cells, 48 actors, 24 personal-script instances, "
            << "on-demand terrain=" << loadedTerrain << "->relocated=" << relocatedTerrain
            << " (<< 300), unload/restart exact\n";
    }

    void checkLiveHostLua(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        require(std::filesystem::create_directories(scratch / "openmw"), "Live Lua scratch already exists");
        require(std::filesystem::create_directories(scratch / "scripts"), "Live Lua scripts dir failed");
        std::filesystem::copy_file(config / "openmw.cfg", scratch / "openmw/openmw.cfg");
        {
            std::ofstream cfg(scratch / "openmw/openmw.cfg", std::ios::app);
            cfg << "\ndata=" << std::quoted(scratch.generic_string()) << "\ncontent=server_lua.omwscripts\n";
        }
        {
            std::ofstream omw(scratch / "server_lua.omwscripts");
            omw << "GLOBAL: scripts/server_tick.lua\n"
                << "NPC: scripts/actor_local.lua\n"
                << "PLAYER: scripts/client_hud.lua\n";
        }
        {
            std::ofstream lua(scratch / "scripts/client_hud.lua");
            // Client-only UI script must be skipped by server admission.
            lua << "local ui = require('openmw.ui')\nreturn {}\n";
        }
        {
            std::ofstream lua(scratch / "scripts/server_tick.lua");
            lua << "local storage = require('openmw.storage')\n"
                << "local async = require('openmw.async')\n"
                << "local sec = storage.globalSection('live_host')\n"
                << "local ticks = 0\n"
                << "local timerCb = async:registerTimerCallback('host_timer', function(arg)\n"
                << "    sec:set('timer_fired', arg.bonus)\n"
                << "end)\n"
                << "return {\n"
                << "    engineHandlers = {\n"
                << "        onSave = function() return { ticks = ticks } end,\n"
                << "        onLoad = function(saved) if saved then ticks = saved.ticks end end,\n"
                << "    },\n"
                << "    eventHandlers = {\n"
                << "        onServerTick = function(data)\n"
                << "            if data.tick == 99 then error('forced lua tick failure') end\n"
                << "            ticks = ticks + 1\n"
                << "            sec:set('ticks', ticks)\n"
                << "            sec:set('activePlayers', data.activePlayers)\n"
                << "            if ticks == 1 then\n"
                << "                async:newSimulationTimer(0.05, timerCb, { bonus = 10 })\n"
                << "            end\n"
                << "            for _, obj in ipairs(data.objects) do\n"
                << "                obj:sendEvent('HostPing', { tick = data.tick })\n"
                << "            end\n"
                << "        end,\n"
                << "    },\n"
                << "}\n";
        }
        {
            std::ofstream lua(scratch / "scripts/actor_local.lua");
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
                << "        HostPing = function(data)\n"
                << "            pings = pings + 1\n"
                << "            lastTick = data.tick\n"
                << "        end,\n"
                << "    },\n"
                << "}\n";
        }

        const auto cell = [](int x) { return CellId::exterior(id<CellSpaceId>(1), x, 100); };
        const std::vector<CellId> cells{cell(2), cell(3), cell(4)};
        const std::array spaces{CellSpaceDeclaration{id<CellSpaceId>(1), CellSpaceKind::Exterior}};
        const auto manifest = ContentManifest::create(testContentManifestId(), spaces, cells,
            id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();
        const auto writeDescriptor = [&](const std::filesystem::path& path, const std::filesystem::path& cfgDir) {
            std::ofstream out(path);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes()) out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(cfgDir.string())
                << "\nplayers auto\nactors \"region_actor\"\nloot 1 0\n";
            for (size_t i = 0; i < cells.size(); ++i)
            {
                out << "exterior " << cells[i].asExterior()->gridX() << " 100\n";
                if (!i) out << "doors auto\n";
                out << "cell exterior:1:" << cells[i].asExterior()->gridX() << ":100\n";
                if (!i) out << "areas " << cells.size() << '\n';
            }
            out << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\n"
                << "authored_ai 1\nstarting_items 1\n\"iron shortsword\" 1 16\n";
        };
        const auto descriptor = scratch / "native.txt";
        writeDescriptor(descriptor, scratch / "openmw");

        const auto transform = [&](int x, int offset) {
            const auto zero = Turn32::fromValue(0);
            return Transform(cell(x), Position3((int64_t(x) * 8192 + offset) * 1024,
                (100 * 8192 + 1000) * 1024ll, 257 * 1024), Orientation3(zero, zero, zero));
        };
        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), transform(3, int(i) * 100),
                LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Credential crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 40));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifest.id()}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        InventoryHost host(descriptor, manifest, *freshRegistry, *crypto, {});
        auto& service = host.service();
        auto& native = dynamic_cast<InventoryService&>(service);

        const auto* lua = host.luaRuntime();
        require(lua != nullptr && lua->admittedScriptCount() == 2 && lua->localObjectCount() >= 1,
            "Live host failed to admit GLOBAL + NPC Lua scripts while skipping PLAYER script");
        const uint64_t firstNpc = native.actorCollisionScene().actorId();

        // Complete character creation for both players so tick simulation is fully established.
        const auto configArg = (scratch / "openmw").string();
        const char* loadoutArgs[]{"exploration-lua", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto catalog = host.characterContent(manifest.id(), transform(3, 100), transform(3, 100));
        require(bool(catalog), "Live Lua character catalog unavailable");
        const CharacterRaceDefinition* race = nullptr;
        for (const auto& value : content.store().get<ESM::Race>())
            if (auto rid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<RaceRecordId>(*rid)); found && !found->appearances.empty())
                { race = found; break; }
        const CharacterClassDefinition* cls = nullptr;
        for (const auto& value : content.store().get<ESM::Class>())
            if (auto cid = characterRecordId(value.mId.getRefIdString()))
                if (auto found = catalog->find(id<ClassRecordId>(*cid))) { cls = found; break; }
        std::optional<BirthsignRecordId> sign;
        for (const auto& value : content.store().get<ESM::BirthSign>())
            if (auto bid = characterRecordId(value.mId.getRefIdString()))
                if (catalog->find(id<BirthsignRecordId>(*bid))) { sign = id<BirthsignRecordId>(*bid); break; }
        require(race && cls && sign, "Live Lua character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "LuaBob" : "LuaAlice"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Live Lua chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = service.prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Live Lua character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        service.synchronizeCells(authority);

        CanonicalWorldTimeState time; time.daysPassed = 42; time.day = 1; time.year = 427;
        const auto world = CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
            QuestJournalCatalog::create(manifestId, {}, {}).value(), FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();

        // 1. Atomic rollback on durability rejection: live Lua state and durable image must stay untouched.
        const auto beforeTick2 = image(service);
        {
            auto rejected = service.prepareNativeTick(authority, id<ServerTick>(2), 1.f / 30, {}, &world);
            require(rejected && rejected->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                == CanonicalDurabilityResult::Rejected, "Rejected tick unexpectedly committed");
            require(lua->committedTick() == 0
                && !lua->inspectGlobalStorageSection("live_host", "ticks").has_value()
                && image(service) == beforeTick2,
                "Rejected durability commit leaked Lua mutations into live host state");
        }

        // 2. Commit ticks 2, 3, 4: verify global storage, local NPC event delivery, and deterministic simulation timer.
        for (uint64_t t : {2ull, 3ull, 4ull})
        {
            auto step = service.prepareNativeTick(authority, id<ServerTick>(t), 1.f / 30, {}, &world);
            require(step && step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Live Lua tick commit failed");
        }
        require(lua->committedTick() == 4
            && lua->inspectGlobalStorageSection("live_host", "ticks") == std::optional<std::string>("3.000000")
            && lua->inspectGlobalStorageSection("live_host", "activePlayers") == std::optional<std::string>("2.000000")
            && lua->inspectGlobalStorageSection("live_host", "timer_fired") == std::optional<std::string>("10.000000")
            && lua->inspectLocalScriptField(firstNpc, "pings") == std::optional<std::string>("3.000000"),
            "Live Lua ticks, server timer, or local NPC event delivery did not commit expected state");

        // 3. Save/restart recovery and post-restart continuation + runtime error rollback.
        const auto saved = image(service);
        const auto decoded = readActorCampaign({reinterpret_cast<const char*>(saved.data()), saved.size()});
        require(!decoded.luaRuntime.empty(), "Durable ActorCampaign omitted Lua runtime slice");

        InventoryHost restarted(descriptor, manifest, *registry, *crypto, saved);
        require(image(restarted.service()) == saved, "Restarted Lua host altered durable bytes");
        const auto* restartedLua = restarted.luaRuntime();
        require(restartedLua != nullptr && restartedLua->committedTick() == 4
            && restartedLua->inspectGlobalStorageSection("live_host", "ticks") == std::optional<std::string>("3.000000")
            && restartedLua->inspectGlobalStorageSection("live_host", "timer_fired") == std::optional<std::string>("10.000000")
            && restartedLua->inspectLocalScriptField(firstNpc, "pings") == std::optional<std::string>("3.000000"),
            "Restarted host lost committed MWLua global storage, timer, or local NPC state");

        restarted.service().synchronizeCells(authority);
        {
            auto step5 = restarted.service().prepareNativeTick(authority, id<ServerTick>(5), 1.f / 30, {}, &world);
            require(step5 && step5->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Post-restart Lua tick 5 failed");
            require(restartedLua->committedTick() == 5
                && restartedLua->inspectGlobalStorageSection("live_host", "ticks") == std::optional<std::string>("4.000000")
                && restartedLua->inspectLocalScriptField(firstNpc, "pings") == std::optional<std::string>("4.000000"),
                "Post-restart Lua continuation did not advance cleanly");
        }
        const auto afterTick5 = image(restarted.service());
        {
            bool threw = false;
            try { (void)restarted.service().prepareNativeTick(authority, id<ServerTick>(99), 1.f / 30, {}, &world); }
            catch (const std::invalid_argument&) { threw = true; }
            require(threw && restartedLua->committedTick() == 5
                && restartedLua->inspectGlobalStorageSection("live_host", "ticks") == std::optional<std::string>("4.000000")
                && image(restarted.service()) == afterTick5,
                "Runtime Lua error was not rejected atomically");
        }

        // 4. Fail-closed admission checks: unadmitted openmw.ui in GLOBAL script and mixed GLOBAL+PLAYER flags.
        const auto expectHostReject = [&](const std::filesystem::path& dir, std::string_view omwText,
            std::string_view scriptName, std::string_view scriptBody, const char* message) {
            std::filesystem::create_directories(dir / "openmw");
            std::filesystem::create_directories(dir / "scripts");
            std::filesystem::copy_file(config / "openmw.cfg", dir / "openmw/openmw.cfg");
            {
                std::ofstream cfg(dir / "openmw/openmw.cfg", std::ios::app);
                cfg << "\ndata=" << std::quoted(dir.generic_string()) << "\ncontent=bad.omwscripts\n";
            }
            { std::ofstream omw(dir / "bad.omwscripts"); omw << omwText; }
            { std::ofstream sc(dir / "scripts" / scriptName); sc << scriptBody; }
            writeDescriptor(dir / "native.txt", dir / "openmw");
            bool threw = false;
            try { InventoryHost bad(dir / "native.txt", manifest, *freshRegistry, *crypto, {}); }
            catch (const std::exception&) { threw = true; }
            require(threw, message);
        };
        expectHostReject(scratch / "bad-ui", "GLOBAL: scripts/bad_ui.lua\n", "bad_ui.lua",
            "local ui = require('openmw.ui')\nreturn {}\n",
            "Server host failed to reject GLOBAL Lua script requiring client openmw.ui");
        expectHostReject(scratch / "bad-mixed", "GLOBAL, PLAYER: scripts/mixed.lua\n", "mixed.lua",
            "return {}\n",
            "Server host failed to reject Lua script mixing GLOBAL and PLAYER flags");

        std::cout << "PASS exploration-host-lua: admitted=" << lua->admittedScriptCount()
            << " locals=" << lua->localObjectCount()
            << " rollback+timers+local-events+restart+fail-closed exact\n";
    }

    void checkSeydaAuto(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings, bool greetingsOnly = false)
    {
        require(std::filesystem::create_directories(scratch), "Seyda auto scratch creation failed");
        const auto configArg = config.string();
        const char* loadoutArgs[]{"seyda-auto", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();
        const auto refId = [](std::string_view s) { return ESM::RefId::stringRefId(s); };
        const auto seydaCenter = ESM::RefId::esm3ExteriorCell(-2, -9);
        const auto engineCells = content.playerAreas(seydaCenter, greetingsOnly ? 0 : 1, 65536, false);
        require(engineCells.size() >= (greetingsOnly ? 8u : 15u), "Seyda Neen neighborhood discovery failed");

        std::vector<CellSpaceDeclaration> spaces{CellSpaceDeclaration{id<CellSpaceId>(1), CellSpaceKind::Exterior}};
        std::vector<CellId> wireCells;
        std::map<ESM::RefId, CellId> engineToWire;
        uint32_t nextInteriorSpace = 2;
        for (const auto& cid : engineCells)
        {
            CellId wire = [&]() {
                if (const auto* ext = cid.getIf<ESM::ESM3ExteriorCellRefId>())
                    return CellId::exterior(id<CellSpaceId>(1), ext->getX(), ext->getY());
                const auto spaceId = id<CellSpaceId>(nextInteriorSpace++);
                spaces.push_back(CellSpaceDeclaration{spaceId, CellSpaceKind::Interior});
                return CellId::interior(spaceId);
            }();
            wireCells.push_back(wire);
            engineToWire.emplace(cid, wire);
        }
        const auto manifest = ContentManifest::create(testContentManifestId(), spaces, wireCells,
            id<AppearanceId>(1000), testMovementProfile()).value();
        const auto manifestId = manifest.id();

        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n";
            for (size_t i = 0; i < engineCells.size(); ++i)
            {
                if (const auto* ext = engineCells[i].getIf<ESM::ESM3ExteriorCellRefId>())
                    out << "exterior " << ext->getX() << ' ' << ext->getY() << '\n';
                else
                    out << "interior " << std::quoted(engineCells[i].getRefIdString()) << '\n';
                if (!i) out << "doors auto\n";
                if (wireCells[i].asExterior())
                    out << "cell exterior:1:" << wireCells[i].asExterior()->gridX() << ':' << wireCells[i].asExterior()->gridY() << '\n';
                else
                    out << "cell interior:" << wireCells[i].asInterior()->cellSpace().value() << '\n';
                if (!i) out << "areas " << engineCells.size() << '\n';
            }
            out << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\nauthored_ai 1\n";
            if (greetingsOnly)
                out << "starting_items 3\n\"common_shirt_01\" 1 8\n\"common_pants_01\" 1 9\n\"gold_001\" 350 -1\n";
            else
                out << "starting_items 1\n\"gold_001\" 350 -1\n";
            out << "stories auto\n";
        }

        // Index exact placements of NPCs, containers, and activators from ESM so we stand near real actors/objects.
        struct PlacedSpot { uint64_t identity = 0; CellId cell; std::array<float, 3> pos{}; float yaw = 0.f; };
        std::map<ESM::RefId, PlacedSpot> npcSpots, contSpots, actSpots;
        for (const auto& cid : engineCells)
        {
            const auto wire = engineToWire.at(cid);
            for (const auto& a : content.placedActors(cid))
                if (!a.mLeveled)
                    npcSpots.emplace(a.mRef.mRefID, PlacedSpot{a.mIdentity, wire,
                        {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}, a.mRef.mPos.rot[2]});
            for (const auto& c : content.placedContainers(cid))
                contSpots.emplace(c.mRef.mRefID, PlacedSpot{c.mIdentity, wire,
                    {c.mRef.mPos.pos[0], c.mRef.mPos.pos[1], c.mRef.mPos.pos[2]}});
            for (const auto& a : content.placedActivators(cid))
                actSpots.emplace(a.mRef.mRefID, PlacedSpot{a.mIdentity, wire,
                    {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}});
        }
        const auto posTransform = [](CellId c, std::array<float, 3> p) {
            const auto zero = Turn32::fromValue(0);
            return Transform(c, Position3(int64_t(std::llround(double(p[0]) * 1024)),
                int64_t(std::llround(double(p[1]) * 1024)), int64_t(std::llround(double(p[2]) * 1024))),
                Orientation3(zero, zero, zero));
        };
        const auto nearSpot = [&](const PlacedSpot& spot, float dx = 48.f, float dy = 0.f, float dz = 8.f) {
            return posTransform(spot.cell, {spot.pos[0] + dx, spot.pos[1] + dy, spot.pos[2] + dz});
        };

        const auto& fargothSpot = npcSpots.at(refId("fargoth"));
        const auto& nucciusSpot = npcSpots.at(refId("vodunius nuccius"));
        const auto& darvameSpot = npcSpots.at(refId("darvame hleran"));
        const auto& hrisskarSpot = npcSpots.at(refId("hrisskar flat-foot"));
        const auto& socuciusSpot = npcSpots.at(refId("chargen class"));
        const auto& forynSpot = npcSpots.at(refId("foryn gilnith"));
        const PlacedSpot processusSpot = npcSpots.contains(refId("processus vitellius")) ? npcSpots.at(refId("processus vitellius")) : fargothSpot;
        const PlacedSpot thavereSpot = npcSpots.contains(refId("thavere vedrano")) ? npcSpots.at(refId("thavere vedrano")) : fargothSpot;
        const PlacedSpot barrelSpot = contSpots.contains(refId("chargen barrel fatigue")) ? contSpots.at(refId("chargen barrel fatigue")) : fargothSpot;
        const PlacedSpot stumpSpot = contSpots.contains(refId("flora_treestump_unique")) ? contSpots.at(refId("flora_treestump_unique")) : fargothSpot;
        const PlacedSpot lookoutSpot = actSpots.contains(refId("active_lookout_unique")) ? actSpots.at(refId("active_lookout_unique")) : fargothSpot;

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(1000),
                nearSpot(fargothSpot, float(i) * 40.f, 0.f, 8.f), LinearVelocity3(0, 0, 0),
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
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 70));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(1000), manifest.id()}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{});

        // Complete character creation for Alice (1) and Bob (2).
        const auto catalog = host->characterContent(manifest.id(), nearSpot(fargothSpot), nearSpot(fargothSpot));
        require(bool(catalog), "Seyda auto character catalog unavailable");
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
        require(race && cls && sign, "Seyda auto character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "SeydaBob" : "SeydaAlice"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Seyda auto chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Seyda auto character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));

        CanonicalWorldTimeState time;
        time.daysPassed = 1; time.day = 16; time.month = 7; time.year = 427;
        time.millisecondsSinceMidnight = 12 * 3600 * 1000; // Noon initially.
        auto makeWorld = [&]() {
            return CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
                QuestJournalCatalog::create(manifestId, {}, {}).value(),
                FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
        };
        uint64_t tick = 2, cmdSeq = 1;
        const auto syncPos = [&](uint64_t player, Transform tr) {
            entities[player - 1] = CanonicalPlayerEntityState(entities[player - 1].playerId(),
                entities[player - 1].entityId(), entities[player - 1].appearanceId(), tr, LinearVelocity3(0, 0, 0),
                entities[player - 1].entityRevision(), *entities[player - 1].authorityEpoch().next(), id<ServerTick>(tick));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        };
        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {}, bool expectRollback = false) {
            const auto world = makeWorld();
            auto step = host->service().prepareNativePlayerTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(cmd), &world, {}, {});
            require(bool(step), "Seyda auto player tick failed to prepare");
            if (expectRollback)
            {
                require(step->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                    == CanonicalDurabilityResult::Rejected, "Rollback did not reject");
                return;
            }
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Seyda auto player tick failed to commit");
            ++tick;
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
            throw std::runtime_error("Expected personal dialogue story view absent");
        };
        const auto questStage = [&](uint64_t player, uint64_t story, std::string_view qname) -> int {
            const auto v = viewStory(player, story);
            for (const auto& q : v.quests)
                if (Misc::StringUtils::ciEqual(q.topic, qname)) return q.index;
            return 0;
        };
        const auto liveNpcPos = [&](uint64_t npcId, const PlacedSpot& fallback) -> PlacedSpot {
            auto& nat = dynamic_cast<InventoryService&>(host->service());
            const auto& scene = nat.actorCollisionScene();
            if (scene.actorId() == npcId)
                return {npcId, fallback.cell, scene.snapshot().mPosition};
            for (const auto& nb : scene.neighborSnapshots())
                if (nb.mActor == npcId)
                    return {npcId, fallback.cell, nb.mPosition};
            return fallback;
        };
        const auto talk = [&](uint64_t player, uint64_t story, const PlacedSpot& speakerSpot,
            std::string_view topic, int32_t choice = -1, bool expectRollback = false,
            std::optional<std::array<float, 3>> offset = std::nullopt) -> ReliablePersonalDialogue {
            const auto spot = liveNpcPos(speakerSpot.identity, speakerSpot);
            const auto d = offset.value_or(std::array<float, 3>{36.f, 0.f, 4.f});
            syncPos(player, nearSpot(spot, d[0], d[1], d[2]));
            const auto before = viewStory(player, story);
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            const auto world = makeWorld();
            ClientDialogueIntent di{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                DialogueIntent{story, speakerSpot.identity, 1, before.revision, std::string(topic), choice}};
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                DialogueIntentCommandProposal{di});
            std::unique_ptr<PreparedNativeInventory> staged;
            require(host->service().appendDialogueIntent(authority, prop, staged, &world),
                ("Dialogue intent rejected for topic " + std::string(topic)).c_str());
            auto step = host->service().prepareNativePlayerTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(staged), &world, {}, {});
            require(bool(step), "Seyda auto dialogue tick failed to prepare");
            if (expectRollback)
            {
                require(step->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                    == CanonicalDurabilityResult::Rejected, "Rollback did not reject");
                return viewStory(player, story);
            }
            const auto projected = host->service().projectPersonalDialogue(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick), step.get());
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Seyda auto dialogue tick failed to commit");
            ++tick;
            for (const auto& v : projected)
                if (v.story == story) return v;
            throw std::runtime_error("Expected projected dialogue story view absent");
        };
        const auto activateObj = [&](uint64_t player, const PlacedSpot& spot) {
            syncPos(player, nearSpot(spot, 32.f, 0.f, 12.f));
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            const auto world = makeWorld();
            InteractiveObjectCommandProposal actProp(id<InteractiveObjectId>(spot.identity), spot.cell,
                plr->transform().position(), ObjectRevision::initial(), ObjectInteractionKind::Activate, std::nullopt);
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()), actProp);
            std::unique_ptr<PreparedNativeInventory> staged;
            require(host->service().appendScriptedActivation(authority, prop, staged, &world),
                "Scripted activation rejected");
            stepTick(std::move(staged));
        };
        const auto invBaseline = [&](uint64_t player) {
            auto proj = host->service().projectInventory(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Inventory projection absent");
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
        const auto takeFromContainer = [&](uint64_t player, const PlacedSpot& spot, std::string_view itemRecord,
            uint32_t count, bool expectRollback = false) {
            syncPos(player, nearSpot(spot, 32.f, 0.f, 12.f));
            const auto proj = invBaseline(player);
            const auto proto = ItemPrototypeId::fromValue(MWWorld::inventoryRecordId(refId(itemRecord))).value();
            const auto contIt = std::ranges::find(proj.containers, id<ContainerId>(spot.identity),
                &ReliableContainerInventoryBaseline::container);
            require(contIt != proj.containers.end(), "Target container absent from projection");
            const auto stackIt = std::ranges::find(contIt->stacks, proto, &CanonicalItemStack::prototypeId);
            require(stackIt != contIt->stacks.end() && stackIt->count >= count, "Item absent from container baseline");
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
            require(bool(staged), ("TakeFromContainer rejected for " + std::string(itemRecord)).c_str());
            stepTick(std::move(staged), expectRollback);
        };
        const auto restartHost = [&]() {
            const auto saved = image(host->service());
            host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, saved);
            require(image(host->service()) == saved, "Restarted Seyda auto host altered durable bytes");
            host->service().synchronizeCells(authority);
        };

        // Initial cell sync + discover auto-admitted stories dynamically (zero hardcoded story IDs!).
        syncPos(1, nearSpot(fargothSpot, 40.f));
        syncPos(2, nearSpot(fargothSpot, 80.f));
        if (!greetingsOnly)
        {
        const uint64_t ringStory = findStoryByTopic(1, "ring");
        const uint64_t nucciusStory = findStoryByTopic(1, "Vodunius Nuccius");
        const uint64_t lookoutStory = findStoryByTopic(1, "Fargoth's hiding place");
        const uint64_t taxmanStory = findStoryByTopic(1, "seen him get angry");
        require(ringStory >= AdmittedContentStories::AutoStoryIdBase
            && nucciusStory >= AdmittedContentStories::AutoStoryIdBase
            && lookoutStory >= AdmittedContentStories::AutoStoryIdBase
            && taxmanStory >= AdmittedContentStories::AutoStoryIdBase,
            "stories auto failed to admit all 4 Seyda Neen stories dynamically");

        // === 1. Unchanged MS_FargothRing (with non-depleting barrel acquisition + rollback + restart + Bob isolation) ===
        {
            const auto beforePickup = image(host->service());
            takeFromContainer(1, barrelSpot, "ring_keley", 1, true); // Durability rollback check.
            require(image(host->service()) == beforePickup && playerItemCount(1, "ring_keley") == 0,
                "Rolled-back ring_keley pickup leaked into canonical state");
            takeFromContainer(1, barrelSpot, "ring_keley", 1);
            require(playerItemCount(1, "ring_keley") == 1 && playerItemCount(2, "ring_keley") == 0,
                "Alice ring_keley acquisition failed");
            const auto fargothRing = talk(1, ringStory, fargothSpot, "ring", -1);
            require(fargothRing.speakerTopics.has_value(), "Fargoth ring dialogue missing speakerTopics");
            require(questStage(1, ringStory, "MS_FargothRing") == 10 && questStage(2, ringStory, "MS_FargothRing") == 0,
                "MS_FargothRing stage 10 failed or leaked to Bob");
            (void)talk(1, ringStory, fargothSpot, "ring", 2);
            require(questStage(1, ringStory, "MS_FargothRing") == 100 && playerItemCount(1, "ring_keley") == 0
                && questStage(2, ringStory, "MS_FargothRing") == 0,
                "MS_FargothRing turn-in failed or leaked to Bob");
            restartHost();
            require(questStage(1, ringStory, "MS_FargothRing") == 100 && questStage(2, ringStory, "MS_FargothRing") == 0,
                "MS_FargothRing state lost on restart");
            // Bob still finds ring_keley in the barrel and completes independently.
            takeFromContainer(2, barrelSpot, "ring_keley", 1);
            (void)talk(2, ringStory, fargothSpot, "ring", -1);
            (void)talk(2, ringStory, fargothSpot, "ring", 2);
            require(questStage(2, ringStory, "MS_FargothRing") == 100 && playerItemCount(2, "ring_keley") == 0,
                "Bob independent MS_FargothRing completion failed");
        }

        // === 2. Unchanged MS_Nuccius (Darvame guest -> Nuccius purchase -> CellChanged Disable for Alice only) ===
        {
            (void)talk(1, nucciusStory, darvameSpot, "Vodunius Nuccius", -1);
            require(questStage(1, nucciusStory, "MS_Nuccius") == 1 && questStage(2, nucciusStory, "MS_Nuccius") == 0,
                "Darvame guest MS_Nuccius 1 failed or leaked to Bob");
            (void)talk(1, nucciusStory, nucciusSpot, "Vodunius Nuccius", -1);
            (void)talk(1, nucciusStory, nucciusSpot, "Vodunius Nuccius", 1);
            require(questStage(1, nucciusStory, "MS_Nuccius") == 100
                && playerItemCount(1, "nuccius_ring") == 1 && playerItemCount(1, "gold_001") == 250
                && questStage(2, nucciusStory, "MS_Nuccius") == 0,
                "Vodunius Nuccius ring purchase failed or leaked");
            // Alice transitions into Tradehouse (CellChanged == 1) -> voduniusScript Disables Nuccius for Alice only.
            syncPos(1, nearSpot(hrisskarSpot, 40.f));
            stepTick();
            syncPos(1, nearSpot(nucciusSpot, 48.f));
            stepTick();
            const auto aliceProj = invBaseline(1);
            const auto bobProj = invBaseline(2);
            require(aliceProj.equipment && std::ranges::find(aliceProj.equipment->hiddenActors, nucciusSpot.identity)
                != aliceProj.equipment->hiddenActors.end(), "Nuccius did not hide for Alice after CellChanged");
            require(bobProj.equipment && std::ranges::find(bobProj.equipment->hiddenActors, nucciusSpot.identity)
                == bobProj.equipment->hiddenActors.end(), "Alice's Nuccius Disable leaked to Bob");
            restartHost();
            const auto bobAfterRestart = invBaseline(2);
            require(bobAfterRestart.equipment && std::ranges::find(bobAfterRestart.equipment->hiddenActors, nucciusSpot.identity)
                == bobAfterRestart.equipment->hiddenActors.end(), "Restart hid Nuccius for Bob");
        }

        // === 3. Full unchanged MS_Lookout (Hrisskar -> Nighttime lookoutScript + Fargoth sneaking -> Stump loot -> Turn-in) ===
        {
            (void)talk(1, lookoutStory, hrisskarSpot, "Fargoth's hiding place", -1);
            require(questStage(1, lookoutStory, "MS_Lookout") == 10, "Hrisskar MS_Lookout 10 failed");
            (void)talk(1, lookoutStory, hrisskarSpot, "Fargoth's hiding place", 1);
            require(questStage(1, lookoutStory, "MS_Lookout") == 20 && questStage(2, lookoutStory, "MS_Lookout") == 0,
                "Hrisskar MS_Lookout 20 failed or leaked");
            // Position Alice atop the lighthouse beside active_lookout_unique at 23:00 (GameHour = 23).
            time.millisecondsSinceMidnight = 23 * 3600 * 1000;
            syncPos(1, nearSpot(lookoutSpot, 24.f, 0.f, 8.f));
            syncPos(2, nearSpot(stumpSpot, 48.f, 0.f, 16.f)); // Bob stands by the stump, watching it stay empty!
            bool sawFargothMoveForAlice = false;
            bool stumpPopulated = false;
            const auto fargothStartPos = liveNpcPos(fargothSpot.identity, fargothSpot).pos;
            for (int step = 0; step < 6500; ++step)
            {
                stepTick();
                if ((step % 60) == 59)
                {
                    const auto aProj = invBaseline(1);
                    if (aProj.equipment)
                        for (const auto& m : aProj.equipment->motions)
                            if (m.placement == fargothSpot.identity)
                            {
                                const float dx = m.position[0] - fargothStartPos[0];
                                const float dy = m.position[1] - fargothStartPos[1];
                                if (dx * dx + dy * dy > 100.f * 100.f) sawFargothMoveForAlice = true;
                            }
                    const auto stIt = std::ranges::find(aProj.containers, id<ContainerId>(stumpSpot.identity),
                        &ReliableContainerInventoryBaseline::container);
                    if (stIt != aProj.containers.end() && stIt->stacks.size() == 3)
                    {
                        stumpPopulated = true;
                        break;
                    }
                }
            }
            require(sawFargothMoveForAlice && stumpPopulated,
                "Nighttime lookoutScript did not step Fargoth via ReferenceStateRouter and populate Alice's stump stash");
            // Verify Bob's stump projection stays empty while Alice sees 300 gold, 1 pick_journeyman_01, 1 ring_keley!
            {
                const auto bProj = invBaseline(2);
                const auto bSt = std::ranges::find(bProj.containers, id<ContainerId>(stumpSpot.identity),
                    &ReliableContainerInventoryBaseline::container);
                require(bSt == bProj.containers.end() || bSt->stacks.empty(),
                    "Alice's foreign stump stash leaked into Bob's stump baseline");
            }
            // Restart mid-quest before looting stump -> foreign stump stash & fargothwalk must recover identically!
            restartHost();
            activateObj(1, stumpSpot);
            require(questStage(1, lookoutStory, "MS_Lookout") == 40 && questStage(2, lookoutStory, "MS_Lookout") == 0,
                "treestumpScript activation did not advance Alice's MS_Lookout to 40");
            // Rollback check on foreign stump take, then loot all 3 items!
            const auto beforeLoot = image(host->service());
            takeFromContainer(1, stumpSpot, "gold_001", 300, true);
            require(image(host->service()) == beforeLoot && playerItemCount(1, "gold_001") == 250,
                "Rolled-back foreign stump take leaked");
            takeFromContainer(1, stumpSpot, "gold_001", 300);
            takeFromContainer(1, stumpSpot, "pick_journeyman_01", 1);
            takeFromContainer(1, stumpSpot, "ring_keley", 1);
            require(playerItemCount(1, "gold_001") == 550
                && playerItemCount(1, "pick_journeyman_01") == 1
                && playerItemCount(1, "ring_keley") == 1,
                "Foreign stump loot did not transfer all 3 items into Alice's inventory");
            // Turn in to Hrisskar: -300 gold, +100 gold -> 350 gold, MS_Lookout 100, Fargoth->ClearForceSneak/AiWander!
            (void)talk(1, lookoutStory, hrisskarSpot, "Fargoth's hiding place", -1);
            require(questStage(1, lookoutStory, "MS_Lookout") == 100 && playerItemCount(1, "gold_001") == 350
                && questStage(2, lookoutStory, "MS_Lookout") == 0,
                "Hrisskar MS_Lookout turn-in failed or leaked to Bob");
            restartHost();
            require(questStage(1, lookoutStory, "MS_Lookout") == 100 && playerItemCount(1, "gold_001") == 350
                && questStage(2, lookoutStory, "MS_Lookout") == 0,
                "MS_Lookout completion lost across restart");
        }

        // === 4. Unchanged MV_DeadTaxman (Processus corpse activation + non-depleting tax record + multi-NPC chain) ===
        {
            activateObj(1, processusSpot);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 10 && questStage(2, taxmanStory, "MV_DeadTaxman") == 0,
                "processusScript corpse activation failed or leaked to Bob");
            takeFromContainer(1, processusSpot, "bk_seydaneentaxrecord", 1);
            require(playerItemCount(1, "bk_seydaneentaxrecord") == 1 && playerItemCount(2, "bk_seydaneentaxrecord") == 0,
                "Non-depleting bk_seydaneentaxrecord acquisition from corpse failed");
            // Socucius Ergalla (chargen class): stage 20 -> Choice 1 -> stage 30/48 (-200 gold -> 150 gold).
            (void)talk(1, taxmanStory, socuciusSpot, "murder of Processus Vitellius", -1);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 20, "Socucius MV_DeadTaxman 20 failed");
            (void)talk(1, taxmanStory, socuciusSpot, "murder of Processus Vitellius", 1);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 48 && playerItemCount(1, "gold_001") == 150,
                "Socucius MV_DeadTaxman 48 failed");
            // Generic Seyda Neen townsperson (Darvame Hleran, cell="Seyda Neen", NotLocal NoLore) -> stage 50!
            (void)talk(1, taxmanStory, darvameSpot, "murder of Processus Vitellius", -1);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 50, "Townsperson MV_DeadTaxman 50 failed");
            // Thavere Vedrano -> "murder of Processus Vitellius" (AddTopic "Processus' Ring" + hyperlink) -> "seen him get angry" -> stage 60!
            (void)talk(1, taxmanStory, thavereSpot, "murder of Processus Vitellius", -1);
            (void)talk(1, taxmanStory, thavereSpot, "seen him get angry", -1);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 60, "Thavere MV_DeadTaxman 60 failed");
            // Foryn Gilnith -> stage 70 -> Choice 5 -> stage 80 + Exquisite_Ring_Processus!
            (void)talk(1, taxmanStory, forynSpot, "murder of Processus Vitellius", -1);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 70, "Foryn MV_DeadTaxman 70 failed");
            (void)talk(1, taxmanStory, forynSpot, "murder of Processus Vitellius", 5);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 80
                && playerItemCount(1, "exquisite_ring_processus") == 1,
                "Foryn Choice 5 peaceful ring failed");
            // Thavere Vedrano -> "Processus' Ring" -> stage 90 + 2x P_Restore_Health_S!
            (void)talk(1, taxmanStory, thavereSpot, "Processus' Ring", -1);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 90
                && playerItemCount(1, "exquisite_ring_processus") == 0
                && playerItemCount(1, "p_restore_health_s") == 2,
                "Thavere Processus' Ring return failed");
            restartHost();
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 90 && questStage(2, taxmanStory, "MV_DeadTaxman") == 0,
                "MV_DeadTaxman recovery failed");
            // Bob independently activates Processus corpse, loots non-depleting tax record, and picks Foryn Choice 6 (SetFight 100 -> stage 85)!
            activateObj(2, processusSpot);
            takeFromContainer(2, processusSpot, "bk_seydaneentaxrecord", 1);
            (void)talk(2, taxmanStory, socuciusSpot, "murder of Processus Vitellius", -1);
            (void)talk(2, taxmanStory, socuciusSpot, "murder of Processus Vitellius", 1);
            (void)talk(2, taxmanStory, darvameSpot, "murder of Processus Vitellius", -1);
            (void)talk(2, taxmanStory, thavereSpot, "murder of Processus Vitellius", -1);
            (void)talk(2, taxmanStory, thavereSpot, "seen him get angry", -1);
            (void)talk(2, taxmanStory, forynSpot, "murder of Processus Vitellius", -1);
            (void)talk(2, taxmanStory, forynSpot, "murder of Processus Vitellius", 6);
            require(questStage(2, taxmanStory, "MV_DeadTaxman") == 85
                && questStage(1, taxmanStory, "MV_DeadTaxman") == 90,
                "Bob Foryn Choice 6 (SetFight 100) failed or affected Alice");
        }
        }

        // === 5. Stock greetings across diverse Seyda Neen NPCs (scripted, merchants, guards, CharGenState == -1) ===
        if (greetingsOnly)
        {
            const std::array<const char*, 9> mustGreet{
                "fargoth", "vodunius nuccius", "darvame hleran", "indrele rathryon",
                "arrille", "hrisskar flat-foot", "elone", "chargen class", "foryn gilnith"
            };
            for (const char* npcId : mustGreet)
            {
                const auto it = npcSpots.find(refId(npcId));
                require(it != npcSpots.end(), (std::string("Seyda Neen NPC missing from neighborhood: ") + npcId).c_str());
                const auto greeted = talk(1, StockDialogueStory, it->second, StockDialogueGreeting, -1);
                require(!greeted.response.empty(),
                    (std::string("Empty stock greeting for Seyda Neen NPC: ") + npcId).c_str());
                require(greeted.speakerTopics.has_value(),
                    (std::string("Missing authoritative speakerTopics for Seyda Neen NPC: ") + npcId).c_str());
                for (const auto& t : *greeted.speakerTopics)
                    require(t.topic.find("(story ") == std::string::npos,
                        ("Non-vanilla story suffix in speakerTopics for " + std::string(npcId)).c_str());
                if (std::string_view(npcId) == "fargoth")
                {
                    const auto ringTopic = std::ranges::find_if(*greeted.speakerTopics, [](const auto& t) {
                        return Misc::StringUtils::ciEqual(t.topic, "ring");
                    });
                    require(ringTopic != greeted.speakerTopics->end() && ringTopic->story != StockDialogueStory,
                        "Fargoth's ring topic did not route to his quest story in speakerTopics");
                }
                if (std::string_view(npcId) == "indrele rathryon")
                {
                    require(std::ranges::none_of(*greeted.speakerTopics, [](const auto& t) {
                        return Misc::StringUtils::ciEqual(t.topic, "ring");
                    }), "Fargoth's ring topic leaked into Indrele Rathryon's speakerTopics");
                }
                std::cout << "  greeting [" << npcId << "] (" << greeted.topics.size()
                          << " known, " << greeted.speakerTopics->size() << " speaker): "
                          << greeted.response.substr(0, 72) << "\n";
            }
            // Verify every topic advertised in speakerTopics on Indrele Rathryon, Darvame Hleran, and Fargoth commits cleanly!
            for (const char* verifyNpc : {"indrele rathryon", "darvame hleran", "fargoth"})
            {
                const auto& spot = npcSpots.at(refId(verifyNpc));
                const auto greeted = talk(1, StockDialogueStory, spot, StockDialogueGreeting, -1);
                require(greeted.speakerTopics.has_value(), "Missing speakerTopics on Seyda Neen verification NPC");
                for (const auto& offered : *greeted.speakerTopics)
                {
                    if (Misc::StringUtils::ciEqual(offered.topic, "ring")
                        || Misc::StringUtils::ciEqual(offered.topic, "Vodunius Nuccius")
                        || Misc::StringUtils::ciEqual(offered.topic, "Fargoth's hiding place"))
                        continue; // Skip quest-advancing/choice topics in the greeting-only check.
                    const auto replied = talk(1, offered.story, spot, offered.topic, -1);
                    require(!replied.response.empty() && replied.speakerTopics.has_value(),
                        ("Advertised speakerTopic failed on " + std::string(verifyNpc) + ": " + offered.topic).c_str());
                }
            }
            // Verify an Imperial guard in Seyda Neen greets cleanly (exercises crime globals & guard filters).
            const PlacedSpot* guardSpot = nullptr;
            const char* matchedGuardId = nullptr;
            for (const char* guardId : {"chargen dock guard", "guard_imperial_town", "imperial guard"})
                if (const auto it = npcSpots.find(refId(guardId)); it != npcSpots.end())
                { guardSpot = &it->second; matchedGuardId = guardId; break; }
            require(guardSpot != nullptr, "Seyda Neen Imperial guard placement missing");
            const auto guardGreeted = talk(1, StockDialogueStory, *guardSpot, StockDialogueGreeting, -1);
            require(!guardGreeted.response.empty(), "Empty stock greeting for Seyda Neen Imperial guard");
            std::cout << "  greeting [" << matchedGuardId << "] (" << guardGreeted.topics.size() << " topics): "
                      << guardGreeted.response.substr(0, 72) << "\n";
            // Verify Arrille responds from across his tradehouse counter (eye-level LOS + reach).
            const auto& arrilleSpot = npcSpots.at(refId("arrille"));
            const auto acrossCounter = talk(1, StockDialogueStory, arrilleSpot, StockDialogueGreeting, -1, false,
                std::array<float, 3>{110.f * std::sin(arrilleSpot.yaw), 110.f * std::cos(arrilleSpot.yaw), 0.f});
            require(!acrossCounter.response.empty(), "Arrille counter-distance greeting returned empty response");
            std::cout << "  greeting [arrille across counter] (" << acrossCounter.topics.size() << " topics): "
                      << acrossCounter.response.substr(0, 72) << "\n";
            // Ask multiple discovered stock topics on Indrele Rathryon & Elone to cross the old 16-topic wire cap cleanly!
            const auto& indreleSpot = npcSpots.at(refId("indrele rathryon"));
            const auto& eloneSpot = npcSpots.at(refId("elone"));
            require(!viewStory(1, StockDialogueStory).topics.empty(), "Seyda Neen stock greetings discovered no stock topics");
            size_t topicsAnswered = 0;
            for (const char* extraTopic : {"someone in particular", "specific place", "services", "little advice",
                "little secret", "latest rumors", "Morrowind lore", "my trade", "background"})
            {
                const auto cur = viewStory(1, StockDialogueStory);
                if (std::ranges::any_of(cur.topics, [&](const std::string& t) {
                        return Misc::StringUtils::ciEqual(t, extraTopic); }))
                {
                    const auto r = talk(1, StockDialogueStory, indreleSpot, extraTopic, -1);
                    require(!r.response.empty(), (std::string("Empty stock topic reply for ") + extraTopic).c_str());
                    std::cout << "  topic [" << extraTopic << "] (" << r.topics.size() << " topics): "
                              << r.response.substr(0, 72) << "\n";
                    ++topicsAnswered;
                }
            }
            for (const char* eloneTopic : {"directions", "Scout", "Silt Strider", "Morrowind lore", "latest rumors"})
            {
                const auto cur = viewStory(1, StockDialogueStory);
                if (std::ranges::any_of(cur.topics, [&](const std::string& t) {
                        return Misc::StringUtils::ciEqual(t, eloneTopic); }))
                {
                    const auto r = talk(1, StockDialogueStory, eloneSpot, eloneTopic, -1);
                    require(!r.response.empty(), (std::string("Empty Elone topic reply for ") + eloneTopic).c_str());
                    std::cout << "  topic [elone:" << eloneTopic << "] (" << r.topics.size() << " topics): "
                              << r.response.substr(0, 72) << "\n";
                    ++topicsAnswered;
                }
            }
            for (const char* guardTopic : {"Imperial Legion", "Morrowind lore", "latest rumors", "my trade", "background"})
            {
                const auto cur = viewStory(1, StockDialogueStory);
                if (std::ranges::any_of(cur.topics, [&](const std::string& t) {
                        return Misc::StringUtils::ciEqual(t, guardTopic); }))
                {
                    const auto r = talk(1, StockDialogueStory, *guardSpot, guardTopic, -1);
                    require(!r.response.empty(), (std::string("Empty guard topic reply for ") + guardTopic).c_str());
                    std::cout << "  topic [guard:" << guardTopic << "] (" << r.topics.size() << " topics): "
                              << r.response.substr(0, 72) << "\n";
                    ++topicsAnswered;
                }
            }
            require(topicsAnswered >= 3, "Too few discovered stock topics answered");
            const auto finalStock = viewStory(1, StockDialogueStory);
            std::cout << "  total discovered stock topics: " << finalStock.topics.size() << " [";
            for (size_t i = 0; i < finalStock.topics.size(); ++i)
                std::cout << (i ? ", " : "") << finalStock.topics[i];
            std::cout << "]\n";
            require(finalStock.topics.size() > 16 && !encodeReliablePersonalDialogue(finalStock).empty(),
                "Stock dialogue did not exceed old 16-topic cap or failed wire encode");
        }

        if (greetingsOnly)
        {
            // Verify walking/patrolling NPC pauses its authored route and turns to face the player
            // for the duration of dialogue, handles concurrent 2-player dialogue, resumes on @close /
            // disconnect / walking out of reach, and preserves rollback atomicity.
            const auto liveNpcSnap = [&](uint64_t npcId) -> ActorSceneSnapshot {
                auto& nat = dynamic_cast<InventoryService&>(host->service());
                const auto& scene = nat.actorCollisionScene();
                if (scene.actorId() == npcId) return scene.snapshot();
                for (const auto& nb : scene.neighborSnapshots())
                    if (nb.mActor == npcId) return nb;
                throw std::runtime_error("Live NPC snapshot missing");
            };
            const auto sendLifecycle = [&](uint64_t player, uint64_t speakerId, std::string_view sentinel,
                bool expectRollback = false, bool expectAccepted = true) {
                const auto* plr = authority.findPlayer(id<PlayerId>(player));
                const uint64_t seq = cmdSeq++;
                const auto world = makeWorld();
                ClientDialogueIntent di{id<SessionId>(player), SessionGeneration::initial(),
                    id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                    DialogueIntent{StockDialogueStory, speakerId, 1, 0, std::string(sentinel), -1}};
                ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                    id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                    EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                    DialogueIntentCommandProposal{di});
                std::unique_ptr<PreparedNativeInventory> staged;
                const bool accepted = host->service().appendDialogueIntent(authority, prop, staged, &world);
                require(accepted == expectAccepted, "Dialogue lifecycle admission mismatch");
                if (!accepted) return;
                stepTick(std::move(staged), expectRollback);
            };
            // Close any lingering dialogue state from the greetings sweep and park both players in Seyda Neen exterior.
            const auto& walkerSpot = npcSpots.at(refId("fargoth"));
            const auto walkerStartPos = liveNpcSnap(walkerSpot.identity).mPosition;
            syncPos(1, nearSpot(walkerSpot, 450.f, 0.f, 8.f));
            syncPos(2, nearSpot(walkerSpot, -450.f, 0.f, 8.f));
            stepTick(); // Prunes any earlier greeting holds cleanly.
            // Step until Fargoth is actively walking along his authored route.
            bool walkerMoved = false;
            for (int t = 0; t < 240; ++t)
            {
                const auto p0 = liveNpcSnap(walkerSpot.identity).mPosition;
                stepTick();
                const auto p1 = liveNpcSnap(walkerSpot.identity).mPosition;
                if (std::hypot(p1[0] - p0[0], p1[1] - p0[1]) > 0.5f)
                { walkerMoved = true; break; }
            }
            require(walkerMoved, "Seyda Neen walking NPC (Fargoth) never moved on authored route");
            (void)walkerStartPos;
            // Player 1 enters dialogue from the East (+60, 0): NPC must stop walking and turn East (+pi/2).
            const auto pausedAt = liveNpcSnap(walkerSpot.identity);
            const PlacedSpot liveWalker{walkerSpot.identity, walkerSpot.cell, pausedAt.mPosition, pausedAt.mYaw};
            const auto greetedWalker = talk(1, StockDialogueStory, liveWalker, StockDialogueGreeting, -1, false,
                std::array<float, 3>{60.f, 0.f, 4.f});
            require(!greetedWalker.response.empty(), "Walking NPC greeting failed");
            const auto afterGreet = liveNpcSnap(walkerSpot.identity);
            for (int t = 0; t < 20; ++t) stepTick();
            const auto held1 = liveNpcSnap(walkerSpot.identity);
            const auto p1Pos = authority.findPlayer(id<PlayerId>(1))->transform().position();
            const float yawToP1 = std::atan2(float(double(p1Pos.x()) / 1024.0) - held1.mPosition[0],
                float(double(p1Pos.y()) / 1024.0) - held1.mPosition[1]);
            const float diffP1 = std::abs(static_cast<float>(
                std::remainder(double(held1.mYaw) - double(yawToP1), 2.0 * 3.141592653589793)));
            require(std::hypot(held1.mPosition[0] - afterGreet.mPosition[0],
                    held1.mPosition[1] - afterGreet.mPosition[1]) < 2.f
                && diffP1 < 0.08f,
                "NPC did not stop route or turn to face player 1 during dialogue");
            // Follow-up topic still succeeds without walking out of reach!
            const auto followUp = talk(1, StockDialogueStory,
                PlacedSpot{walkerSpot.identity, walkerSpot.cell, held1.mPosition, held1.mYaw},
                "little advice", -1, false, std::array<float, 3>{60.f, 0.f, 4.f});
            require(!followUp.response.empty(), "Follow-up topic failed while NPC held in dialogue");
            // Player 2 enters dialogue from the West (-60, 0): NPC stays stopped and turns West (-pi/2).
            const auto greetedP2 = talk(2, StockDialogueStory,
                PlacedSpot{walkerSpot.identity, walkerSpot.cell, held1.mPosition, held1.mYaw},
                StockDialogueGreeting, -1, false, std::array<float, 3>{-60.f, 0.f, 4.f});
            require(!greetedP2.response.empty(), "Player 2 concurrent dialogue failed");
            for (int t = 0; t < 20; ++t) stepTick();
            const auto held2 = liveNpcSnap(walkerSpot.identity);
            const auto p2Pos = authority.findPlayer(id<PlayerId>(2))->transform().position();
            const float yawToP2 = std::atan2(float(double(p2Pos.x()) / 1024.0) - held2.mPosition[0],
                float(double(p2Pos.y()) / 1024.0) - held2.mPosition[1]);
            const float diffP2 = std::abs(static_cast<float>(
                std::remainder(double(held2.mYaw) - double(yawToP2), 2.0 * 3.141592653589793)));
            require(std::hypot(held2.mPosition[0] - held1.mPosition[0],
                    held2.mPosition[1] - held1.mPosition[1]) < 2.f
                && diffP2 < 0.08f,
                "NPC did not stay paused or turn to face player 2 in concurrent dialogue");
            // Rollback on @close must NOT release Player 2's dialogue hold.
            sendLifecycle(2, walkerSpot.identity, StockDialogueClose, true, true);
            for (int t = 0; t < 15; ++t) stepTick();
            const auto stillFacingP2 = liveNpcSnap(walkerSpot.identity);
            const float diffStillP2 = std::abs(static_cast<float>(
                std::remainder(double(stillFacingP2.mYaw) - double(yawToP2), 2.0 * 3.141592653589793)));
            require(diffStillP2 < 0.08f, "Rolled-back @close leaked dialogue release");
            // Player 2 closes dialogue: NPC stays paused for Player 1 and turns back East toward Player 1.
            sendLifecycle(2, walkerSpot.identity, StockDialogueClose, false, true);
            for (int t = 0; t < 20; ++t) stepTick();
            const auto backToP1 = liveNpcSnap(walkerSpot.identity);
            const float diffBackP1 = std::abs(static_cast<float>(
                std::remainder(double(backToP1.mYaw) - double(yawToP1), 2.0 * 3.141592653589793)));
            require(std::hypot(backToP1.mPosition[0] - held1.mPosition[0],
                    backToP1.mPosition[1] - held1.mPosition[1]) < 2.f
                && diffBackP1 < 0.08f,
                "Closing player 2 did not keep NPC paused facing remaining player 1");
            // Player 1 closes dialogue: NPC resumes walking its authored route!
            sendLifecycle(1, walkerSpot.identity, StockDialogueClose, false, true);
            bool resumedWalking = false;
            for (int t = 0; t < 240; ++t)
            {
                stepTick();
                const auto cur = liveNpcSnap(walkerSpot.identity);
                if (std::hypot(cur.mPosition[0] - backToP1.mPosition[0],
                        cur.mPosition[1] - backToP1.mPosition[1]) > 8.f)
                { resumedWalking = true; break; }
            }
            require(resumedWalking, "NPC did not resume its authored route after dialogue closed");
            // @open from far away must be rejected; @open within reach holds NPC, and disconnecting releases NPC.
            const auto afterResume = liveNpcSnap(walkerSpot.identity);
            syncPos(1, nearSpot(PlacedSpot{walkerSpot.identity, walkerSpot.cell, afterResume.mPosition}, 450.f, 0.f, 8.f));
            sendLifecycle(1, walkerSpot.identity, StockDialogueOpen, false, false);
            syncPos(1, nearSpot(PlacedSpot{walkerSpot.identity, walkerSpot.cell, afterResume.mPosition}, 0.f, 60.f, 4.f));
            sendLifecycle(1, walkerSpot.identity, StockDialogueOpen, false, true);
            const auto openedPos = liveNpcSnap(walkerSpot.identity);
            for (int t = 0; t < 15; ++t) stepTick();
            const auto openedHeld = liveNpcSnap(walkerSpot.identity);
            require(std::hypot(openedHeld.mPosition[0] - openedPos.mPosition[0],
                    openedHeld.mPosition[1] - openedPos.mPosition[1]) < 2.f,
                "@open did not pause walking NPC");
            // Disconnect player 1 (keep player 2 online in exterior so cell stays active): NPC must resume walking!
            const auto savedSessions = sessions;
            sessions.erase(sessions.begin());
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            bool resumedAfterDisconnect = false;
            for (int t = 0; t < 240; ++t)
            {
                stepTick();
                const auto cur = liveNpcSnap(walkerSpot.identity);
                if (std::hypot(cur.mPosition[0] - openedHeld.mPosition[0],
                        cur.mPosition[1] - openedHeld.mPosition[1]) > 8.f)
                { resumedAfterDisconnect = true; break; }
            }
            sessions = savedSessions;
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            require(resumedAfterDisconnect, "NPC did not resume walking after player in dialogue disconnected");
            std::cout << "PASS exploration-seyda-greetings: 10 Seyda Neen NPCs + Arrille counter LOS + discovered stock topic + dialogue route pause/turn/resume verified\n";
            return;
        }
        std::cout << "PASS exploration-seyda-auto: MS_FargothRing + MS_Nuccius + full MS_Lookout (nighttime ReferenceStateRouter + foreign stump stash/loot) + MV_DeadTaxman (corpse + multi-NPC) + Seyda Neen stock greetings verified end-to-end with stories auto, A/B isolation, rollback & restart\n";
    }

    void checkTrAuto(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        require(std::filesystem::create_directories(scratch), "TR auto scratch creation failed");
        const auto configArg = config.string();
        const char* loadoutArgs[]{"tr-auto", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();
        const auto refId = [](std::string_view s) { return ESM::RefId::stringRefId(s); };
        const auto towerCell = refId("Gah Sadrith, Tel Darys: Upper Tower");
        const auto wireTower = CellId::interior(id<CellSpaceId>(2));
        const std::array spaces{CellSpaceDeclaration{id<CellSpaceId>(2), CellSpaceKind::Interior}};
        const std::array cells{wireTower};
        const auto manifest = ContentManifest::create(testContentManifestId(), spaces, cells,
            id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();

        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "interior " << std::quoted(towerCell.getRefIdString()) << "\ndoors auto\ncell interior:2\nareas 1\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\nauthored_ai 1\n"
                << "stories auto\n";
        }

        struct Spot { uint64_t id = 0; std::array<float, 3> pos{}; };
        Spot eldale{}, ultern{};
        for (const auto& a : content.placedActors(towerCell))
        {
            if (a.mRef.mRefID == refId("TR_m1_T_Eldale"))
                eldale = {a.mIdentity, {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}};
            else if (a.mRef.mRefID == refId("TR_m1_Ultern"))
                ultern = {a.mIdentity, {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}};
        }
        require(eldale.id != 0 && ultern.id != 0, "TR Duel of Riddles NPCs absent from Upper Tower");
        const auto nearPos = [&](const Spot& s, float dx = 40.f) {
            const auto zero = Turn32::fromValue(0);
            return Transform(wireTower, Position3(int64_t(std::llround(double(s.pos[0] + dx) * 1024)),
                int64_t(std::llround(double(s.pos[1]) * 1024)), int64_t(std::llround(double(s.pos[2] + 8.f) * 1024))),
                Orientation3(zero, zero, zero));
        };

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), nearPos(ultern, float(i) * 32.f),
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
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 90));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifest.id()}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{});

        const auto catalog = host->characterContent(manifest.id(), nearPos(ultern), nearPos(ultern));
        require(bool(catalog), "TR auto character catalog unavailable");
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
        require(race && cls && sign, "TR auto character choices unavailable");
        for (size_t i = 0; i < 2; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{i ? "TRBob" : "TRAlice"},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "TR chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "TR character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        host->service().synchronizeCells(authority);

        CanonicalWorldTimeState time; time.daysPassed = 1; time.day = 16; time.month = 7; time.year = 427;
        const auto world = CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
            QuestJournalCatalog::create(manifestId, {}, {}).value(),
            FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
        uint64_t tick = 2, cmdSeq = 1;

        const auto viewStory = [&](uint64_t player, uint64_t story) -> ReliablePersonalDialogue {
            for (const auto& v : host->service().projectPersonalDialogue(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick)))
                if (v.story == story) return v;
            throw std::runtime_error("TR story absent");
        };
        const auto questStage = [&](uint64_t player, uint64_t story) -> int {
            const auto v = viewStory(player, story);
            for (const auto& q : v.quests)
                if (Misc::StringUtils::ciEqual(q.topic, "TR_M1_GS_MQ_4")) return q.index;
            return 0;
        };
        uint64_t riddlesStory = 0;
        for (const auto& v : host->service().projectPersonalDialogue(
            authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick)))
            for (const auto& t : v.topics)
                if (Misc::StringUtils::ciEqual(t, "puzzling riddles")) riddlesStory = v.story;
        require(riddlesStory >= AdmittedContentStories::AutoStoryIdBase,
            "stories auto failed to admit TR Duel of Riddles dynamically");

        const auto moveNear = [&](uint64_t player, const Spot& s) {
            entities[player - 1] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(
                entities[player - 1], id<ServerTick>(tick), nearPos(s, 32.f), LinearVelocity3(0, 0, 0)));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        };
        const auto talk = [&](uint64_t player, const Spot& speaker, std::string_view topic,
            int32_t choice = -1, bool expectRollback = false) {
            moveNear(player, speaker);
            const auto before = viewStory(player, riddlesStory);
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientDialogueIntent di{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                DialogueIntent{riddlesStory, speaker.id, 1, before.revision, std::string(topic), choice}};
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                DialogueIntentCommandProposal{di});
            std::unique_ptr<PreparedNativeInventory> staged;
            require(host->service().appendDialogueIntent(authority, prop, staged, &world),
                ("TR dialogue rejected for " + std::string(topic)).c_str());
            auto step = host->service().prepareNativePlayerTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(staged), &world, {}, {});
            require(bool(step), "TR player tick failed to prepare");
            if (expectRollback)
            {
                require(step->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                    == CanonicalDurabilityResult::Rejected, "TR rollback did not reject");
                return;
            }
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "TR tick failed to commit");
            ++tick;
        };

        // 1. Both Alice and Bob talk to guest NPC TR_m1_Ultern ("little advice" -> stage 5).
        talk(1, ultern, "little advice");
        require(questStage(1, riddlesStory) == 5 && questStage(2, riddlesStory) == 0,
            "TR Ultern little advice failed or leaked to Bob");
        talk(2, ultern, "little advice");
        require(questStage(2, riddlesStory) == 5, "TR Bob Ultern little advice failed");

        // 2. Concurrent Duel of Riddles with Mistress Eldale: Alice answers all 5 riddles (5->10->20->30->40->50).
        const auto* riddlesDial = store.get<ESM::Dialogue>().search(refId("puzzling riddles"));
        require(riddlesDial != nullptr, "TR puzzling riddles topic absent");
        std::array<std::pair<int32_t, int>, 5> answers{{{0, 10}, {0, 20}, {0, 30}, {0, 40}, {0, 50}}};
        for (auto& [choiceId, stage] : answers)
        {
            const std::string needle = "TR_M1_GS_MQ_4 " + std::to_string(stage);
            for (const auto& info : riddlesDial->mInfo)
            {
                if (info.mResultScript.find(needle) == std::string::npos) continue;
                for (const auto& sel : info.mSelects)
                    if (sel.mFunction == ESM::DialogueCondition::Function_Choice)
                        choiceId = std::holds_alternative<int32_t>(sel.mValue)
                            ? std::get<int32_t>(sel.mValue) : int32_t(std::get<float>(sel.mValue));
            }
            require(choiceId >= 1 && choiceId <= 5, "TR riddle winning choice absent from ESM");
        }
        // First open concurrently for Alice & Bob.
        talk(1, eldale, "puzzling riddles", -1);
        talk(2, eldale, "puzzling riddles", -1);
        require(viewStory(1, riddlesStory).choices.size() == 5 && viewStory(2, riddlesStory).choices.size() == 5,
            "Concurrent TR riddle prompt missing choices");
        // Durability rollback on a wrong answer for Alice must leave Alice at stage 5.
        const auto beforeRollback = image(host->service());
        talk(1, eldale, "puzzling riddles", 1, true);
        require(image(host->service()) == beforeRollback && questStage(1, riddlesStory) == 5,
            "TR wrong-answer durability rollback leaked");

        for (size_t r = 0; r < answers.size(); ++r)
        {
            if (r > 0) talk(1, eldale, "puzzling riddles", -1);
            talk(1, eldale, "puzzling riddles", answers[r].first);
            require(questStage(1, riddlesStory) == answers[r].second && questStage(2, riddlesStory) == 5,
                "TR riddle answer failed or leaked into Bob");
            if (r == 2)
            {
                // Mid-quest save & restart exact recovery!
                const auto saved = image(host->service());
                host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, saved);
                require(image(host->service()) == saved && questStage(1, riddlesStory) == 30
                    && questStage(2, riddlesStory) == 5, "Mid-riddles TR restart altered state");
                host->service().synchronizeCells(authority);
            }
        }
        // Bob picks a wrong answer (1 -> stage 60, Goodbye) independently without affecting Alice (stage 50, finished).
        talk(2, eldale, "puzzling riddles", 1);
        require(questStage(2, riddlesStory) == 60 && questStage(1, riddlesStory) == 50,
            "Bob wrong-answer path failed or mutated Alice");
        const auto finalSaved = image(host->service());
        host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, finalSaved);
        require(image(host->service()) == finalSaved
            && questStage(1, riddlesStory) == 50 && questStage(2, riddlesStory) == 60,
            "Final TR restart recovery mismatch");

        std::cout << "PASS exploration-tr-auto: unchanged TR Duel of Riddles (TR_M1_GS_MQ_4, TR_m1_Ultern + TR_m1_T_Eldale) "
                  << "verified end-to-end with stories auto, concurrent A/B isolation, rollback & restart\n";
    }

    void checkSeydaParty(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        std::filesystem::remove_all(scratch);
        require(std::filesystem::create_directories(scratch), "Seyda party scratch creation failed");
        const auto configArg = config.string();
        const char* loadoutArgs[]{"seyda-party", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();
        const auto refId = [](std::string_view s) { return ESM::RefId::stringRefId(s); };
        const auto seydaCenter = ESM::RefId::esm3ExteriorCell(-2, -9);
        const auto engineCells = content.playerAreas(seydaCenter, 1, 65536, false);
        require(engineCells.size() >= 15, "Seyda party radius-1 did not discover expected neighborhood");

        std::vector<CellSpaceDeclaration> spaces{CellSpaceDeclaration{id<CellSpaceId>(1), CellSpaceKind::Exterior}};
        std::vector<CellId> wireCells;
        std::map<ESM::RefId, CellId> engineToWire;
        uint32_t nextInteriorSpace = 2;
        for (const auto& cid : engineCells)
        {
            CellId wire = [&]() {
                if (const auto* ext = cid.getIf<ESM::ESM3ExteriorCellRefId>())
                    return CellId::exterior(id<CellSpaceId>(1), ext->getX(), ext->getY());
                const auto spaceId = id<CellSpaceId>(nextInteriorSpace++);
                spaces.push_back(CellSpaceDeclaration{spaceId, CellSpaceKind::Interior});
                return CellId::interior(spaceId);
            }();
            wireCells.push_back(wire);
            engineToWire.emplace(cid, wire);
        }
        const auto manifest = ContentManifest::create(testContentManifestId(), spaces, wireCells,
            id<AppearanceId>(1000), testMovementProfile()).value();
        const auto manifestId = manifest.id();

        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n";
            for (size_t i = 0; i < engineCells.size(); ++i)
            {
                if (const auto* ext = engineCells[i].getIf<ESM::ESM3ExteriorCellRefId>())
                    out << "exterior " << ext->getX() << ' ' << ext->getY() << '\n';
                else
                    out << "interior " << std::quoted(engineCells[i].getRefIdString()) << '\n';
                if (!i) out << "doors auto\n";
                if (wireCells[i].asExterior())
                    out << "cell exterior:1:" << wireCells[i].asExterior()->gridX() << ':' << wireCells[i].asExterior()->gridY() << '\n';
                else
                    out << "cell interior:" << wireCells[i].asInterior()->cellSpace().value() << '\n';
                if (!i) out << "areas " << engineCells.size() << '\n';
            }
            const std::string weaponRec = store.get<ESM::Weapon>().search(refId("daedric longsword"))
                ? "daedric longsword" : "iron longsword";
            out << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\nauthored_ai 1\n"
                << "starting_items 2\n\"gold_001\" 350 -1\n" << std::quoted(weaponRec) << " 1 16\n"
                << "stories auto\n";
        }

        struct PlacedSpot { uint64_t identity = 0; CellId cell; std::array<float, 3> pos{}; float yaw = 0.f; };
        std::map<ESM::RefId, PlacedSpot> npcSpots, contSpots, actSpots;
        for (const auto& cid : engineCells)
        {
            const auto wire = engineToWire.at(cid);
            for (const auto& a : content.placedActors(cid))
                if (!a.mLeveled)
                    npcSpots.emplace(a.mRef.mRefID, PlacedSpot{a.mIdentity, wire,
                        {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}, a.mRef.mPos.rot[2]});
            for (const auto& c : content.placedContainers(cid))
                contSpots.emplace(c.mRef.mRefID, PlacedSpot{c.mIdentity, wire,
                    {c.mRef.mPos.pos[0], c.mRef.mPos.pos[1], c.mRef.mPos.pos[2]}});
            for (const auto& a : content.placedActivators(cid))
                actSpots.emplace(a.mRef.mRefID, PlacedSpot{a.mIdentity, wire,
                    {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}});
        }
        const auto posTransform = [](CellId c, std::array<float, 3> p) {
            const auto zero = Turn32::fromValue(0);
            return Transform(c, Position3(int64_t(std::llround(double(p[0]) * 1024)),
                int64_t(std::llround(double(p[1]) * 1024)), int64_t(std::llround(double(p[2]) * 1024))),
                Orientation3(zero, zero, zero));
        };
        const auto nearSpot = [&](const PlacedSpot& spot, float dx = 48.f, float dy = 0.f, float dz = 8.f) {
            return posTransform(spot.cell, {spot.pos[0] + dx, spot.pos[1] + dy, spot.pos[2] + dz});
        };

        const auto& fargothSpot = npcSpots.at(refId("fargoth"));
        const auto& nucciusSpot = npcSpots.at(refId("vodunius nuccius"));
        const auto& darvameSpot = npcSpots.at(refId("darvame hleran"));
        const auto& hrisskarSpot = npcSpots.at(refId("hrisskar flat-foot"));
        const auto& processusSpot = npcSpots.at(refId("processus vitellius"));
        const auto& socuciusSpot = npcSpots.at(refId("chargen class"));
        const auto& thavereSpot = npcSpots.at(refId("thavere vedrano"));
        const auto& forynSpot = npcSpots.at(refId("foryn gilnith"));
        const auto& barrelSpot = contSpots.at(refId("chargen barrel fatigue"));

        // Three players: Alice (1), Bob (2), Charlie (3).
        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2, 3})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(1000),
                nearSpot(fargothSpot, float(i) * 40.f, 0.f, 8.f), LinearVelocity3(0, 0, 0),
                EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2, 3})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 120));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(1000), manifest.id()}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{});

        const auto catalog = host->characterContent(manifest.id(), nearSpot(fargothSpot), nearSpot(fargothSpot));
        require(bool(catalog), "Seyda party character catalog unavailable");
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
        require(race && cls && sign, "Seyda party character choices unavailable");
        const char* names[3]{"PartyAlice", "PartyBob", "PartyCharlie"};
        for (size_t i = 0; i < 3; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{names[i]},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "Seyda party chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Seyda party character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));

        CanonicalWorldTimeState time;
        time.daysPassed = 1; time.day = 16; time.month = 7; time.year = 427;
        time.millisecondsSinceMidnight = 12 * 3600 * 1000;
        auto makeWorld = [&]() {
            return CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
                QuestJournalCatalog::create(manifestId, {}, {}).value(),
                FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
        };
        uint64_t tick = 2, cmdSeq = 1;
        auto setOnline = [&](std::initializer_list<uint64_t> onlineIds) {
            sessions.clear();
            for (uint64_t p : onlineIds)
                sessions.emplace_back(id<SessionId>(p), SessionGeneration::initial(), id<PlayerId>(p), id<EntityId>(p), std::nullopt);
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        };
        const auto syncPos = [&](uint64_t player, Transform tr) {
            entities[player - 1] = CanonicalPlayerEntityState(entities[player - 1].playerId(),
                entities[player - 1].entityId(), entities[player - 1].appearanceId(), tr, LinearVelocity3(0, 0, 0),
                entities[player - 1].entityRevision(), *entities[player - 1].authorityEpoch().next(), id<ServerTick>(tick));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        };
        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {}, bool expectRollback = false) {
            const auto world = makeWorld();
            auto step = host->service().prepareNativePlayerTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(cmd), &world, {}, {});
            require(bool(step), "Seyda party tick failed to prepare");
            if (expectRollback)
            {
                require(step->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                    == CanonicalDurabilityResult::Rejected, "Rollback did not reject");
                return;
            }
            require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Seyda party tick failed to commit");
            ++tick;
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
            throw std::runtime_error("Expected Seyda party story view absent");
        };
        const auto questStage = [&](uint64_t player, uint64_t story, std::string_view qname) -> int {
            const auto v = viewStory(player, story);
            for (const auto& q : v.quests)
                if (Misc::StringUtils::ciEqual(q.topic, qname)) return q.index;
            return 0;
        };
        const auto personalStateFor = [&](uint64_t player, uint64_t story) -> PersonalScripts::Instance {
            const auto bytes = image(host->service());
            const auto decoded = readActorCampaign({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
            auto& nat = dynamic_cast<InventoryService&>(host->service());
            const auto restored = nat.characterBinding().mPersonalScripts->restore(decoded.personalScripts);
            for (const auto& inst : restored)
                if (inst.last.character == player && inst.last.story == story) return inst;
            throw std::runtime_error("Expected personal story instance absent");
        };
        const auto liveNpcPos = [&](uint64_t npcId, const PlacedSpot& fallback) -> PlacedSpot {
            auto& nat = dynamic_cast<InventoryService&>(host->service());
            const auto& scene = nat.actorCollisionScene();
            if (scene.actorId() == npcId)
                return {npcId, fallback.cell, scene.snapshot().mPosition};
            for (const auto& nb : scene.neighborSnapshots())
                if (nb.mActor == npcId)
                    return {npcId, fallback.cell, nb.mPosition};
            return fallback;
        };
        const auto sendParty = [&](uint64_t caller, PartyIntent intent, bool expectAccept = true, bool expectRollback = false) {
            const auto* plr = authority.findPlayer(id<PlayerId>(caller));
            const uint64_t seq = cmdSeq++;
            ClientPartyCommand pc{id<SessionId>(caller), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick), intent};
            const auto wire = encodeClientPartyCommand(pc);
            if (!wire.empty())
                require(decodeClientPartyCommand(wire) == pc, "ClientPartyCommand wire round-trip mismatch");
            ServerCommandProposal prop(id<SessionId>(caller), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                PartyCommandProposal{pc});
            std::unique_ptr<PreparedNativeInventory> staged;
            const bool accepted = host->service().appendPartyCommand(authority, prop, staged);
            require(accepted == expectAccept, expectAccept ? "Party command unexpectedly rejected" : "Party command unexpectedly accepted");
            if (accepted)
                stepTick(std::move(staged), expectRollback);
        };
        const auto talk = [&](uint64_t player, uint64_t story, const PlacedSpot& speakerSpot,
            std::string_view topic, int32_t choice = -1, bool expectAccept = true) {
            const auto spot = liveNpcPos(speakerSpot.identity, speakerSpot);
            syncPos(player, nearSpot(spot, 36.f, 0.f, 4.f));
            const auto before = viewStory(player, story);
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            const auto world = makeWorld();
            ClientDialogueIntent di{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                DialogueIntent{story, speakerSpot.identity, 1, before.revision, std::string(topic), choice}};
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                DialogueIntentCommandProposal{di});
            std::unique_ptr<PreparedNativeInventory> staged;
            const bool accepted = host->service().appendDialogueIntent(authority, prop, staged, &world);
            require(accepted == expectAccept, expectAccept ? "Seyda party dialogue rejected" : "Seyda party dialogue unexpectedly accepted");
            if (accepted)
                stepTick(std::move(staged));
        };
        const auto activateObj = [&](uint64_t player, const PlacedSpot& spot) {
            syncPos(player, nearSpot(spot, 32.f, 0.f, 12.f));
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            const auto world = makeWorld();
            InteractiveObjectCommandProposal actProp(id<InteractiveObjectId>(spot.identity), spot.cell,
                plr->transform().position(), ObjectRevision::initial(), ObjectInteractionKind::Activate, std::nullopt);
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()), actProp);
            std::unique_ptr<PreparedNativeInventory> staged;
            require(host->service().appendScriptedActivation(authority, prop, staged, &world),
                "Seyda party scripted activation rejected");
            stepTick(std::move(staged));
        };
        const auto invBaseline = [&](uint64_t player) {
            auto proj = host->service().projectInventory(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick));
            require(bool(proj) && !proj->playerInventory.empty(), "Inventory projection absent");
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
        const auto takeFromContainer = [&](uint64_t player, const PlacedSpot& spot, std::string_view itemRecord, uint32_t count) {
            syncPos(player, nearSpot(spot, 32.f, 0.f, 12.f));
            const auto proj = invBaseline(player);
            const auto proto = ItemPrototypeId::fromValue(MWWorld::inventoryRecordId(refId(itemRecord))).value();
            const auto contIt = std::ranges::find(proj.containers, id<ContainerId>(spot.identity),
                &ReliableContainerInventoryBaseline::container);
            require(contIt != proj.containers.end(), "Container absent from baseline");
            const auto stackIt = std::ranges::find(contIt->stacks, proto, &CanonicalItemStack::prototypeId);
            require(stackIt != contIt->stacks.end() && stackIt->count >= count, "Item absent from container");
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
            require(bool(staged), "TakeFromContainer rejected");
            stepTick(std::move(staged));
        };
        const auto restartHost = [&]() {
            const auto saved = image(host->service());
            host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, saved);
            require(image(host->service()) == saved, "Restarted Seyda party host altered durable bytes");
            host->service().synchronizeCells(authority);
        };

        for (uint64_t p : {1, 2, 3}) syncPos(p, nearSpot(fargothSpot, float(p) * 32.f));
        const uint64_t ringStory = findStoryByTopic(1, "ring");
        const uint64_t nucciusStory = findStoryByTopic(1, "Vodunius Nuccius");
        const uint64_t lookoutStory = findStoryByTopic(1, "Fargoth's hiding place");
        const uint64_t taxmanStory = findStoryByTopic(1, "seen him get angry");
        require(ringStory >= AdmittedContentStories::AutoStoryIdBase
            && nucciusStory >= AdmittedContentStories::AutoStoryIdBase
            && lookoutStory >= AdmittedContentStories::AutoStoryIdBase
            && taxmanStory >= AdmittedContentStories::AutoStoryIdBase,
            "stories auto failed to admit all 4 Seyda Neen stories for party integration");

        // === 1. Mutual opt-in enforcement, StockDialogueStory rejection, rollback & MS_FargothRing + late-join helper ===
        {
            sendParty(1, {StockDialogueStory, 501, 1, 1, PartyCommandKind::Enroll, false}, false);
            sendParty(2, {ringStory, 501, 1, 2, PartyCommandKind::Enroll, false}, false); // Party 501 doesn't exist yet.
            sendParty(1, {ringStory, 501, 1, 2, PartyCommandKind::Enroll, false}, false); // Alice cannot force-enroll Bob.
            const auto beforeEnroll = image(host->service());
            sendParty(1, {ringStory, 501, 1, 1, PartyCommandKind::Enroll, false}, true, true); // Rollback check.
            require(image(host->service()) == beforeEnroll, "Rolled-back party creation leaked");
            sendParty(1, {ringStory, 501, 1, 1, PartyCommandKind::Enroll, false});
            sendParty(2, {ringStory, 501, 1, 2, PartyCommandKind::Enroll, false});
            const auto aView = viewStory(1, ringStory);
            const auto bView = viewStory(2, ringStory);
            require(aView.encounter && bView.encounter
                && aView.encounter->partyId == 501 && bView.encounter->partyId == 501
                && aView.encounter->controller == 1 && bView.encounter->controller == 1
                && !aView.encounter->helper && !bView.encounter->helper,
                "Party enrollment did not project partyId/controller to both members");

            takeFromContainer(1, barrelSpot, "ring_keley", 1);
            takeFromContainer(2, barrelSpot, "ring_keley", 1);
            // Non-controller Bob cannot initiate shared party dialogue.
            talk(2, ringStory, fargothSpot, "ring", -1, false);
            // Controller Alice opens Fargoth ring -> both Alice and Bob reach stage 10 with choices!
            talk(1, ringStory, fargothSpot, "ring", -1);
            require(questStage(1, ringStory, "MS_FargothRing") == 10
                && questStage(2, ringStory, "MS_FargothRing") == 10
                && questStage(3, ringStory, "MS_FargothRing") == 0,
                "Controller Fargoth step did not advance both members or leaked to Charlie");
            // Late join: Charlie (stage 0) cannot join compatibly; joins as helper instead!
            sendParty(3, {ringStory, 501, 1, 3, PartyCommandKind::Enroll, false}, false);
            sendParty(3, {ringStory, 501, 1, 3, PartyCommandKind::Enroll, true});
            const auto cHelperView = viewStory(3, ringStory);
            require(cHelperView.encounter && cHelperView.encounter->partyId == 501 && cHelperView.encounter->helper,
                "Late-joining helper enrollment projection missing");
            // Helper Charlie cannot drive party dialogue.
            talk(3, ringStory, fargothSpot, "ring", 2, false);
            // Controller Alice returns ring -> both Alice & Bob pay their own ring_keley and hit 100; helper Charlie stays 0!
            talk(1, ringStory, fargothSpot, "ring", 2);
            require(questStage(1, ringStory, "MS_FargothRing") == 100 && playerItemCount(1, "ring_keley") == 0
                && questStage(2, ringStory, "MS_FargothRing") == 100 && playerItemCount(2, "ring_keley") == 0
                && questStage(3, ringStory, "MS_FargothRing") == 0,
                "MS_FargothRing co-op turn-in failed or wrongly advanced helper Charlie");
        }

        // === 2. MS_Nuccius: guest NPC Darvame + per-character costs/rewards + RewardReceipts + restart + physical split ===
        {
            sendParty(1, {nucciusStory, 502, 1, 1, PartyCommandKind::Enroll, false});
            sendParty(2, {nucciusStory, 502, 1, 2, PartyCommandKind::Enroll, false});
            sendParty(3, {nucciusStory, 502, 1, 3, PartyCommandKind::Enroll, true}); // Charlie as helper.
            // Guest NPC Darvame advances Alice & Bob to stage 1; helper Charlie stays at 0.
            talk(1, nucciusStory, darvameSpot, "Vodunius Nuccius", -1);
            require(questStage(1, nucciusStory, "MS_Nuccius") == 1
                && questStage(2, nucciusStory, "MS_Nuccius") == 1
                && questStage(3, nucciusStory, "MS_Nuccius") == 0,
                "Guest NPC Darvame party step failed or advanced helper");
            talk(1, nucciusStory, nucciusSpot, "Vodunius Nuccius", -1);
            talk(1, nucciusStory, nucciusSpot, "Vodunius Nuccius", 1);
            // Both Alice & Bob pay 100 gold and EACH receives their own nuccius_ring + distinct RewardReceipt!
            require(questStage(1, nucciusStory, "MS_Nuccius") == 100
                && questStage(2, nucciusStory, "MS_Nuccius") == 100
                && questStage(3, nucciusStory, "MS_Nuccius") == 0
                && playerItemCount(1, "gold_001") == 250 && playerItemCount(1, "nuccius_ring") == 1
                && playerItemCount(2, "gold_001") == 250 && playerItemCount(2, "nuccius_ring") == 1
                && playerItemCount(3, "gold_001") == 350 && playerItemCount(3, "nuccius_ring") == 0,
                "MS_Nuccius per-character stock rewards/costs or helper exclusion failed");
            const auto aliceNuccius = personalStateFor(1, nucciusStory);
            const auto bobNuccius = personalStateFor(2, nucciusStory);
            const auto charlieNuccius = personalStateFor(3, nucciusStory);
            require(aliceNuccius.rewardReceipts.size() == 1 && aliceNuccius.rewardReceipts[0].recipient == 1
                && aliceNuccius.rewardReceipts[0].partyId == 502
                && bobNuccius.rewardReceipts.size() == 1 && bobNuccius.rewardReceipts[0].recipient == 2
                && bobNuccius.rewardReceipts[0].partyId == 502
                && charlieNuccius.rewardReceipts.empty(),
                "Durable per-character RewardReceipts missing or wrongly granted to helper");
            restartHost();
            require(playerItemCount(1, "nuccius_ring") == 1 && playerItemCount(2, "nuccius_ring") == 1
                && playerItemCount(3, "nuccius_ring") == 0
                && personalStateFor(1, nucciusStory).rewardReceipts.size() == 1
                && personalStateFor(2, nucciusStory).rewardReceipts.size() == 1,
                "Restart duplicated or lost MS_Nuccius party rewards/receipts");
            // Alice triggers CellChanged -> voduniusScript Disables Nuccius for Alice only; Bob cleanly splits!
            syncPos(1, nearSpot(hrisskarSpot, 40.f));
            stepTick();
            syncPos(1, nearSpot(nucciusSpot, 48.f));
            stepTick();
            const auto aProj = invBaseline(1);
            const auto bProj = invBaseline(2);
            require(aProj.equipment && std::ranges::find(aProj.equipment->hiddenActors, nucciusSpot.identity)
                != aProj.equipment->hiddenActors.end(), "Nuccius did not hide for Alice");
            require(bProj.equipment && std::ranges::find(bProj.equipment->hiddenActors, nucciusSpot.identity)
                == bProj.equipment->hiddenActors.end(), "Alice's Nuccius Disable leaked to Bob");
            const auto bobSplit = personalStateFor(2, nucciusStory);
            require(bobSplit.party.partyId == 0 && bobSplit.party.separated,
                "Incompatible scheduled Disable did not cleanly separate Bob from party 502");
        }

        // === 3. MV_DeadTaxman: 3-player co-op -> kick -> leader disconnect -> handoff -> no retroactive rewards -> independent finish ===
        {
            for (uint64_t p : {1, 2, 3})
            {
                activateObj(p, processusSpot);
                takeFromContainer(p, processusSpot, "bk_seydaneentaxrecord", 1);
            }
            sendParty(1, {taxmanStory, 503, 1, 1, PartyCommandKind::Enroll, false});
            sendParty(2, {taxmanStory, 503, 1, 2, PartyCommandKind::Enroll, false});
            sendParty(3, {taxmanStory, 503, 1, 3, PartyCommandKind::Enroll, false});
            // Controller Alice leads all 3 through Socucius (each pays 200 gold!) -> Darvame -> Thavere (stage 60).
            talk(1, taxmanStory, socuciusSpot, "murder of Processus Vitellius", -1);
            talk(1, taxmanStory, socuciusSpot, "murder of Processus Vitellius", 1);
            talk(1, taxmanStory, darvameSpot, "murder of Processus Vitellius", -1);
            talk(1, taxmanStory, thavereSpot, "murder of Processus Vitellius", -1);
            talk(1, taxmanStory, thavereSpot, "seen him get angry", -1);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 60
                && questStage(2, taxmanStory, "MV_DeadTaxman") == 60
                && questStage(3, taxmanStory, "MV_DeadTaxman") == 60
                && playerItemCount(1, "gold_001") == 50
                && playerItemCount(2, "gold_001") == 50
                && playerItemCount(3, "gold_001") == 150,
                "3-player MV_DeadTaxman multi-NPC co-op chain failed");

            // Controller Alice kicks Charlie -> Charlie leaves party 503 cleanly at stage 60.
            sendParty(1, {taxmanStory, 0, 0, 3, PartyCommandKind::Leave, false});
            require(personalStateFor(3, taxmanStory).party.partyId == 0
                && personalStateFor(3, taxmanStory).party.separated
                && questStage(3, taxmanStory, "MV_DeadTaxman") == 60,
                "Kick did not separate Charlie while preserving stage 60");

            // Leader Alice disconnects -> next tick automatically suspends Alice and clears controller to 0!
            setOnline({2, 3});
            stepTick();
            const auto bobLeaderless = viewStory(2, taxmanStory);
            require(bobLeaderless.encounter && bobLeaderless.encounter->partyId == 503
                && bobLeaderless.encounter->controller == 0
                && personalStateFor(1, taxmanStory).party.suspended,
                "Leader disconnect did not auto-suspend Alice and clear party controller");
            // Bob cannot advance leaderless party until claiming leadership!
            talk(2, taxmanStory, forynSpot, "murder of Processus Vitellius", -1, false);
            sendParty(2, {taxmanStory, 0, 2, 0, PartyCommandKind::TransferController, false});
            require(viewStory(2, taxmanStory).encounter->controller == 2,
                "Bob failed to claim leadership after leader disconnect");
            // Bob finishes Foryn Choice 5 + Thavere -> earns ring + 2x p_restore_health_s!
            talk(2, taxmanStory, forynSpot, "murder of Processus Vitellius", -1);
            talk(2, taxmanStory, forynSpot, "murder of Processus Vitellius", 5);
            talk(2, taxmanStory, thavereSpot, "Processus' Ring", -1);
            require(questStage(2, taxmanStory, "MV_DeadTaxman") == 90
                && playerItemCount(2, "p_restore_health_s") == 2
                && personalStateFor(2, taxmanStory).rewardReceipts.size() == 2,
                "New leader Bob failed to complete MV_DeadTaxman");

            // Alice reconnects -> still at stage 60, ZERO retroactive rewards!
            setOnline({1, 2, 3});
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 60
                && playerItemCount(1, "exquisite_ring_processus") == 0
                && playerItemCount(1, "p_restore_health_s") == 0
                && personalStateFor(1, taxmanStory).rewardReceipts.empty(),
                "Offline suspended Alice received retroactive rewards/progress");
            // Incompatible Resume as full member rejected; self-leave succeeds -> independent completion!
            sendParty(1, {taxmanStory, 0, 0, 0, PartyCommandKind::Resume, false}, false);
            sendParty(1, {taxmanStory, 0, 0, 1, PartyCommandKind::Leave, false});
            talk(1, taxmanStory, forynSpot, "murder of Processus Vitellius", -1);
            talk(1, taxmanStory, forynSpot, "murder of Processus Vitellius", 5);
            talk(1, taxmanStory, thavereSpot, "Processus' Ring", -1);
            require(questStage(1, taxmanStory, "MV_DeadTaxman") == 90
                && playerItemCount(1, "p_restore_health_s") == 2
                && personalStateFor(1, taxmanStory).rewardReceipts.size() == 2,
                "Alice independent continuation after disconnect/leave failed");

            // Kicked Charlie independently picks Foryn Choice 6 (stage 85, SetFight 100)!
            talk(3, taxmanStory, forynSpot, "murder of Processus Vitellius", -1);
            talk(3, taxmanStory, forynSpot, "murder of Processus Vitellius", 6);
            require(questStage(3, taxmanStory, "MV_DeadTaxman") == 85
                && questStage(1, taxmanStory, "MV_DeadTaxman") == 90
                && questStage(2, taxmanStory, "MV_DeadTaxman") == 90,
                "Kicked Charlie independent Choice 6 branch failed or mutated Alice/Bob");
        }

        // === 4. MS_Lookout Dissolve + Shared Kill XP + final exact restart recovery ===
        {
            sendParty(1, {lookoutStory, 504, 1, 1, PartyCommandKind::Enroll, false});
            sendParty(2, {lookoutStory, 504, 1, 2, PartyCommandKind::Enroll, false});
            talk(1, lookoutStory, hrisskarSpot, "Fargoth's hiding place", -1);
            require(questStage(1, lookoutStory, "MS_Lookout") == 10 && questStage(2, lookoutStory, "MS_Lookout") == 10,
                "MS_Lookout party Hrisskar intro failed");

            // Shared combat kill XP: Alice & Bob are in active party 504; Charlie is NOT in party 504.
            // Alice defeats Foryn Gilnith in his shack via native melee -> Bob gains +1.f LongBlade XP, Charlie gains 0!
            const auto teleportPos = [&](uint64_t player, Transform tr) {
                const auto& cur = entities[player - 1];
                entities[player - 1] = CanonicalPlayerEntityState(cur.playerId(), cur.entityId(), cur.appearanceId(),
                    tr, LinearVelocity3(0, 0, 0), cur.entityRevision().next().value(),
                    cur.authorityEpoch().next().value(), id<ServerTick>(tick));
                authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
                host->service().synchronizeCells(authority);
            };
            teleportPos(1, nearSpot(forynSpot, 48.f, 0.f, 4.f));
            teleportPos(2, nearSpot(forynSpot, -64.f, 0.f, 4.f));
            teleportPos(3, nearSpot(fargothSpot, 80.f, 0.f, 8.f));
            stepTick(); // Synchronize player physics hulls into Foryn's shack.
            const size_t lbStat = 11 + size_t(ESM::Skill::refIdToIndex(ESM::Skill::LongBlade));
            const auto readCombat = [&]() {
                const auto bytes = image(host->service());
                return readActorCampaign({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
            };
            const auto beforeCombat = readCombat();
            const float bobBeforeXp = beforeCombat.combat->actors[1][lbStat][4];
            const float charlieBeforeXp = beforeCombat.combat->actors[2][lbStat][4];
            const auto forynPlaceIt = std::ranges::find(beforeCombat.combat->npcPlacements, forynSpot.identity);
            require(forynPlaceIt != beforeCombat.combat->npcPlacements.end(), "Foryn combat placement absent");
            const size_t forynIdx = size_t(forynPlaceIt - beforeCombat.combat->npcPlacements.begin());
            bool forynKilled = false;
            size_t swingsAccepted = 0;
            auto anchorPos = forynSpot.pos;
            for (int iter = 0; iter < 600 && !forynKilled; ++iter)
            {
                const auto core = readCombat();
                const auto spotNow = liveNpcPos(forynSpot.identity, forynSpot);
                const float mdx = spotNow.pos[0] - anchorPos[0], mdy = spotNow.pos[1] - anchorPos[1];
                if (mdx * mdx + mdy * mdy > 64.f * 64.f)
                {
                    teleportPos(1, nearSpot(spotNow, 44.f, 0.f, 4.f));
                    anchorPos = spotNow.pos;
                }
                const bool canSwing = (!core.combat->swings[0] || !core.combat->swings[0]->pending())
                    && !core.combat->hitRecoveryTicks[0];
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
                    if (swing) ++swingsAccepted;
                }
                stepTick(std::move(swing));
                const auto after = readCombat();
                const auto& fLife = forynIdx == 0 ? *after.life : after.neighborLives.at(forynIdx - 1);
                if (fLife.respawnTick)
                {
                    require(after.combat->actors[1][lbStat][4] == bobBeforeXp + 1.f
                        && after.combat->actors[2][lbStat][4] == charlieBeforeXp,
                        "Shared kill XP did not credit online party member Bob exclusively");
                    forynKilled = true;
                }
            }
            if (!forynKilled)
            {
                const auto diag = readCombat();
                std::fprintf(stderr, "seyda-party melee diag: swings=%zu aliceHp=%.2f forynHp=%.2f\n",
                    swingsAccepted, diag.combat->actors[0][8][2], diag.combat->actors[3 + forynIdx][8][2]);
            }
            require(forynKilled, "Alice failed to defeat Foryn for party shared kill XP proof");
            for (int settle = 0; settle < 90; ++settle)
            {
                const auto core = readCombat();
                if ((!core.combat->swings[0] || !core.combat->swings[0]->pending()) && !core.combat->hitRecoveryTicks[0])
                    break;
                stepTick();
            }

            // Dissolve party 504 -> both Alice & Bob separate cleanly and resolve Hrisskar independently.
            sendParty(1, {lookoutStory, 0, 0, 0, PartyCommandKind::Dissolve, false});
            require(personalStateFor(1, lookoutStory).party.partyId == 0
                && personalStateFor(2, lookoutStory).party.partyId == 0
                && personalStateFor(1, lookoutStory).party.separated
                && personalStateFor(2, lookoutStory).party.separated,
                "Dissolve did not separate all party members");
            talk(1, lookoutStory, hrisskarSpot, "Fargoth's hiding place", 1);
            require(questStage(1, lookoutStory, "MS_Lookout") == 20 && questStage(2, lookoutStory, "MS_Lookout") == 10,
                "Post-dissolve Alice choice leaked into Bob");
            restartHost();
            require(questStage(1, lookoutStory, "MS_Lookout") == 20
                && questStage(2, lookoutStory, "MS_Lookout") == 10
                && playerItemCount(1, "p_restore_health_s") == 2
                && playerItemCount(2, "p_restore_health_s") == 2
                && readCombat().combat->actors[1][lbStat][4] == bobBeforeXp + 1.f,
                "Final Seyda party restart recovery mismatch");
        }

        std::cout << "PASS exploration-seyda-party: 3-player stories auto Seyda Neen parties (MS_FargothRing, MS_Nuccius, "
                  << "MV_DeadTaxman, MS_Lookout) verified via ClientPartyCommand: opt-in, helper, late join, per-character "
                  << "stock rewards & RewardReceipts, kick, disconnect/auto-suspend/leader handoff, dissolve, shared kill XP & restart\n";
    }

    void checkTrParty(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings)
    {
        std::filesystem::remove_all(scratch);
        require(std::filesystem::create_directories(scratch), "TR party scratch creation failed");
        const auto configArg = config.string();
        const char* loadoutArgs[]{"tr-party", "--config", configArg.c_str()};
        Loadout content(readLoadoutOptions(3, loadoutArgs));
        const auto& store = content.store();
        const auto refId = [](std::string_view s) { return ESM::RefId::stringRefId(s); };
        const auto towerCell = refId("Gah Sadrith, Tel Darys: Upper Tower");
        const auto wireTower = CellId::interior(id<CellSpaceId>(2));
        const std::array spaces{CellSpaceDeclaration{id<CellSpaceId>(2), CellSpaceKind::Interior}};
        const std::array cells{wireTower};
        const auto manifest = ContentManifest::create(testContentManifestId(), spaces, cells,
            id<AppearanceId>(4), testMovementProfile()).value();
        const auto manifestId = manifest.id();

        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : manifestId.bytes())
                out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << std::dec << "\nconfig " << std::quoted(config.string())
                << "\nplayers auto\nactors \"player\"\nloot 1 0\n"
                << "interior " << std::quoted(towerCell.getRefIdString()) << "\ndoors auto\ncell interior:2\nareas 1\n"
                << "actors auto " << std::quoted(settings.string()) << "\nrespawn 27000\nauthored_ai 1\n"
                << "stories auto\n";
        }

        struct Spot { uint64_t id = 0; std::array<float, 3> pos{}; };
        Spot eldale{}, ultern{};
        for (const auto& a : content.placedActors(towerCell))
        {
            if (a.mRef.mRefID == refId("TR_m1_T_Eldale"))
                eldale = {a.mIdentity, {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}};
            else if (a.mRef.mRefID == refId("TR_m1_Ultern"))
                ultern = {a.mIdentity, {a.mRef.mPos.pos[0], a.mRef.mPos.pos[1], a.mRef.mPos.pos[2]}};
        }
        require(eldale.id != 0 && ultern.id != 0, "TR Duel of Riddles NPCs absent from Upper Tower");
        const auto nearPos = [&](const Spot& s, float dx = 40.f) {
            const auto zero = Turn32::fromValue(0);
            return Transform(wireTower, Position3(int64_t(std::llround(double(s.pos[0] + dx) * 1024)),
                int64_t(std::llround(double(s.pos[1]) * 1024)), int64_t(std::llround(double(s.pos[2] + 8.f) * 1024))),
                Orientation3(zero, zero, zero));
        };

        std::vector<CanonicalPlayerEntityState> entities;
        std::vector<CanonicalSessionProgress> sessions;
        for (uint64_t i : {1, 2, 3})
        {
            entities.emplace_back(id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), nearPos(ultern, float(i) * 28.f),
                LinearVelocity3(0, 0, 0), EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial());
            sessions.emplace_back(id<SessionId>(i), SessionGeneration::initial(), id<PlayerId>(i), id<EntityId>(i), std::nullopt);
        }
        auto authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "Crypto unavailable");
        struct Storage : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2, 3})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i + 150));
            records.push_back({{id<PlayerId>(i), id<EntityId>(i), id<AppearanceId>(4), manifest.id()}, digest,
                std::nullopt, CharacterProfile::fresh()});
        }
        auto freshRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        auto host = std::make_unique<InventoryHost>(descriptor, manifest, *freshRegistry, *crypto, std::span<const std::byte>{});

        const auto catalog = host->characterContent(manifest.id(), nearPos(ultern), nearPos(ultern));
        require(bool(catalog), "TR party character catalog unavailable");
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
        require(race && cls && sign, "TR party character choices unavailable");
        const char* names[3]{"TRPartyAlice", "TRPartyBob", "TRPartyCharlie"};
        for (size_t i = 0; i < 3; ++i)
        {
            auto profile = CharacterProfile::fresh();
            const std::array<CharacterCreationChoice, 5> choices{
                SetCharacterName{names[i]},
                SetCharacterAppearance{race->appearances.front()},
                SetCharacterClass{CharacterClass{cls->id}},
                SetCharacterBirthsign{*sign},
                CompleteCharacterCreation{}
            };
            for (const auto& choice : choices)
            {
                auto next = applyCharacterCreation(profile, *catalog, {profile.revision(), choice});
                require(std::holds_alternative<CharacterProfile>(next), "TR party chargen failed");
                profile = std::get<CharacterProfile>(std::move(next));
            }
            auto done = host->service().prepareCharacterCompletion(authority, id<PlayerId>(i + 1), profile, id<ServerTick>(1));
            require(done && done->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "TR party character commit failed");
            records[i].characterProfile = std::move(profile);
            records[i].savedPlayer = entities[i];
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        host->service().synchronizeCells(authority);

        CanonicalWorldTimeState time; time.daysPassed = 1; time.day = 16; time.month = 7; time.year = 427;
        const auto world = CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
            QuestJournalCatalog::create(manifestId, {}, {}).value(),
            FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
        uint64_t tick = 2, cmdSeq = 1;

        const auto viewStory = [&](uint64_t player, uint64_t story) -> ReliablePersonalDialogue {
            for (const auto& v : host->service().projectPersonalDialogue(
                authority, id<SessionId>(player), id<ServerTick>(tick), id<CanonicalRevision>(tick)))
                if (v.story == story) return v;
            throw std::runtime_error("TR party story absent");
        };
        const auto questStage = [&](uint64_t player, uint64_t story) -> int {
            const auto v = viewStory(player, story);
            for (const auto& q : v.quests)
                if (Misc::StringUtils::ciEqual(q.topic, "TR_M1_GS_MQ_4")) return q.index;
            return 0;
        };
        uint64_t riddlesStory = 0;
        for (const auto& v : host->service().projectPersonalDialogue(
            authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick)))
            for (const auto& t : v.topics)
                if (Misc::StringUtils::ciEqual(t, "puzzling riddles")) riddlesStory = v.story;
        require(riddlesStory >= AdmittedContentStories::AutoStoryIdBase,
            "stories auto failed to admit TR Duel of Riddles for party test");

        const auto moveNear = [&](uint64_t player, const Spot& s) {
            entities[player - 1] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(
                entities[player - 1], id<ServerTick>(tick), nearPos(s, 32.f), LinearVelocity3(0, 0, 0)));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(entities, sessions));
            host->service().synchronizeCells(authority);
        };
        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {}) {
            auto step = host->service().prepareNativePlayerTick(
                authority, id<ServerTick>(tick), 1.f / 30, std::move(cmd), &world, {}, {});
            require(step && step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "TR party tick failed");
            ++tick;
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
            require(accepted == expectAccept, expectAccept ? "TR party command rejected" : "TR party command unexpectedly accepted");
            if (accepted) stepTick(std::move(staged));
        };
        const auto talk = [&](uint64_t player, const Spot& speaker, std::string_view topic,
            int32_t choice = -1, bool expectAccept = true) {
            moveNear(player, speaker);
            const auto before = viewStory(player, riddlesStory);
            const auto* plr = authority.findPlayer(id<PlayerId>(player));
            const uint64_t seq = cmdSeq++;
            ClientDialogueIntent di{id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                DialogueIntent{riddlesStory, speaker.id, 1, before.revision, std::string(topic), choice}};
            ServerCommandProposal prop(id<SessionId>(player), SessionGeneration::initial(),
                id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                DialogueIntentCommandProposal{di});
            std::unique_ptr<PreparedNativeInventory> staged;
            const bool accepted = host->service().appendDialogueIntent(authority, prop, staged, &world);
            require(accepted == expectAccept, expectAccept ? "TR party dialogue rejected" : "TR party dialogue unexpectedly accepted");
            if (accepted) stepTick(std::move(staged));
        };

        // 1. Alice creates party 601, Bob joins compatibly; controller Alice talks to guest TR_m1_Ultern -> both stage 5!
        sendParty(1, {riddlesStory, 601, 1, 1, PartyCommandKind::Enroll, false});
        sendParty(2, {riddlesStory, 601, 1, 2, PartyCommandKind::Enroll, false});
        talk(2, ultern, "little advice", -1, false); // Non-controller rejected.
        talk(1, ultern, "little advice");
        require(questStage(1, riddlesStory) == 5 && questStage(2, riddlesStory) == 5 && questStage(3, riddlesStory) == 0,
            "TR party guest Ultern did not advance both Alice & Bob or leaked to Charlie");

        // 2. Late-join Charlie (stage 0) rejected as compatible participant; admitted as helper!
        sendParty(3, {riddlesStory, 601, 1, 3, PartyCommandKind::Enroll, false}, false);
        sendParty(3, {riddlesStory, 601, 1, 3, PartyCommandKind::Enroll, true});
        require(viewStory(3, riddlesStory).encounter && viewStory(3, riddlesStory).encounter->helper,
            "TR party helper Charlie status missing");

        // Extract winning riddle choices from TR ESM dynamically.
        const auto* riddlesDial = store.get<ESM::Dialogue>().search(refId("puzzling riddles"));
        require(riddlesDial != nullptr, "TR puzzling riddles topic absent");
        std::array<std::pair<int32_t, int>, 5> answers{{{0, 10}, {0, 20}, {0, 30}, {0, 40}, {0, 50}}};
        for (auto& [choiceId, stage] : answers)
        {
            const std::string needle = "TR_M1_GS_MQ_4 " + std::to_string(stage);
            for (const auto& info : riddlesDial->mInfo)
            {
                if (info.mResultScript.find(needle) == std::string::npos) continue;
                for (const auto& sel : info.mSelects)
                    if (sel.mFunction == ESM::DialogueCondition::Function_Choice)
                        choiceId = std::holds_alternative<int32_t>(sel.mValue)
                            ? std::get<int32_t>(sel.mValue) : int32_t(std::get<float>(sel.mValue));
            }
            require(choiceId >= 1 && choiceId <= 5, "TR riddle winning choice absent");
        }

        // 3. Controller choice delegation through Riddles 1..3 (stages 10, 20, 30) + mid-quest restart recovery!
        for (size_t r = 0; r < 3; ++r)
        {
            talk(1, eldale, "puzzling riddles", -1);
            require(viewStory(1, riddlesStory).choices.size() == 5
                && viewStory(2, riddlesStory).choices.size() == 5
                && viewStory(3, riddlesStory).choices.empty(),
                "TR party riddle prompt did not present choices to Alice & Bob only");
            talk(1, eldale, "puzzling riddles", answers[r].first);
            require(questStage(1, riddlesStory) == answers[r].second
                && questStage(2, riddlesStory) == answers[r].second
                && questStage(3, riddlesStory) == 0,
                "TR party controller choice did not advance Alice & Bob together or leaked to helper");
        }
        {
            const auto saved = image(host->service());
            host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, saved);
            require(image(host->service()) == saved
                && questStage(1, riddlesStory) == 30 && questStage(2, riddlesStory) == 30
                && questStage(3, riddlesStory) == 0
                && viewStory(1, riddlesStory).encounter->partyId == 601
                && viewStory(2, riddlesStory).encounter->partyId == 601
                && viewStory(3, riddlesStory).encounter->helper,
                "Mid-riddles TR party restart recovery mismatch");
            host->service().synchronizeCells(authority);
        }

        // 4. Dissent split on Riddle 4: Alice opens choices; Bob dissents with wrong choice 1 -> Bob splits to stage 60!
        talk(1, eldale, "puzzling riddles", -1);
        require(viewStory(1, riddlesStory).choices.size() == 5 && viewStory(2, riddlesStory).choices.size() == 5,
            "Riddle 4 choices missing before dissent split");
        // Pick a guaranteed wrong choice (different from answers[3].first).
        const int32_t wrongChoice = answers[3].first == 1 ? 2 : 1;
        talk(2, eldale, "puzzling riddles", wrongChoice);
        const auto bobAfterDissent = viewStory(2, riddlesStory);
        const auto aliceAfterDissent = viewStory(1, riddlesStory);
        require(questStage(2, riddlesStory) == 60
            && bobAfterDissent.encounter && bobAfterDissent.encounter->partyId == 0 && bobAfterDissent.encounter->separated
            && questStage(1, riddlesStory) == 30
            && aliceAfterDissent.encounter && aliceAfterDissent.encounter->partyId == 601
            && aliceAfterDissent.choices.size() == 5,
            "TR party dissent split failed to separate Bob cleanly before Alice committed");

        // 5. Alice finishes Riddles 4 & 5 -> stage 50; Bob stays at 60; helper Charlie stays at 0!
        talk(1, eldale, "puzzling riddles", answers[3].first);
        require(questStage(1, riddlesStory) == 40 && questStage(2, riddlesStory) == 60 && questStage(3, riddlesStory) == 0,
            "Post-dissent Alice Riddle 4 failed");
        talk(1, eldale, "puzzling riddles", -1);
        talk(1, eldale, "puzzling riddles", answers[4].first);
        require(questStage(1, riddlesStory) == 50 && questStage(2, riddlesStory) == 60 && questStage(3, riddlesStory) == 0,
            "Post-dissent Alice Riddle 5 failed");

        // 6. Final exact restart recovery!
        const auto finalSaved = image(host->service());
        host = std::make_unique<InventoryHost>(descriptor, manifest, *registry, *crypto, finalSaved);
        require(image(host->service()) == finalSaved
            && questStage(1, riddlesStory) == 50 && questStage(2, riddlesStory) == 60 && questStage(3, riddlesStory) == 0
            && viewStory(1, riddlesStory).encounter->partyId == 601
            && viewStory(2, riddlesStory).encounter->partyId == 0 && viewStory(2, riddlesStory).encounter->separated
            && viewStory(3, riddlesStory).encounter->helper,
            "Final TR party restart recovery mismatch");

        std::cout << "PASS exploration-tr-party: 3-player stories auto TR Duel of Riddles (TR_M1_GS_MQ_4) verified via "
                  << "ClientPartyCommand: guest Ultern co-op, late-join helper, controller choice delegation, dissent split & restart\n";
    }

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
        require(manifest.openWorld() && manifest.cells().empty(), "Expected open-world manifest");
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
            return CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
                QuestJournalCatalog::create(manifestId, {}, {}).value(),
                FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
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
            auto step = host->service().prepareNativePlayerTick(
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
            const LocomotionIntent intent(LocomotionMode::Run, plr->transform().orientation().z(),
                LinearVelocity3(0, 0, 0), plr->transform().position(), plr->transform().orientation(), ctrl);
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
            auto step = host->service().prepareNativePlayerTick(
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
                manifestId, ServerConfigurationId::fromBytes(cfgBytes).value(), {}, {}).value();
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
            const auto scripts = CanonicalScriptState::initial(persistId.scriptStateCatalog()).value();
            const auto world = makeWorld();
            require(file.commit(reducer.latestPublication(), reducer.canonicalRevision(), {}, nullptr, nullptr, nullptr,
                    nullptr, &world, &scripts, savedBytes) == CanonicalDurabilityResult::Committed,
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
            return CanonicalWorldState::initial(time, GlobalVariableCatalog::create({}).value(),
                QuestJournalCatalog::create(manifestId, {}, {}).value(),
                FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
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
                const LocomotionIntent intent(LocomotionMode::Run, plr->transform().orientation().z(),
                    LinearVelocity3(0, 0, 0), plr->transform().position(), plr->transform().orientation(), ctrl);
                controls.emplace_back(id<SessionId>(1), SessionGeneration::initial(),
                    id<CommandSequence>(seq), id<CommandId>(seq), id<CanonicalRevision>(tick),
                    EntityPrecondition(plr->entityId(), plr->entityRevision(), plr->authorityEpoch()),
                    PlayerLocomotionCommandProposal(id<LocomotionInputTick>(tick), id<LocomotionInputSequence>(seq), intent));
            }
            const auto world = makeWorld();
            const auto tPrep = Clock::now();
            auto step = host->service().prepareNativePlayerTick(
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
        auto baseWorld = CanonicalWorldState::initial(initTime, GlobalVariableCatalog::create({}).value(),
            QuestJournalCatalog::create(manifestId, {}, {}).value(),
            FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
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
            auto step = host->service().prepareNativePlayerTick(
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
            manifestId, ServerConfigurationId::fromBytes(cfgBytes).value(), {}, {}).value();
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
            const auto scripts = CanonicalScriptState::initial(persistId.scriptStateCatalog()).value();
            require(file.commit(reducer.latestPublication(), reducer.canonicalRevision(), {}, nullptr, nullptr, nullptr,
                    nullptr, &worldState, &scripts, savedBytes) == CanonicalDurabilityResult::Committed,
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
        auto baseWorld = CanonicalWorldState::initial(initTime, GlobalVariableCatalog::create({}).value(),
            QuestJournalCatalog::create(manifestId, {}, {}).value(),
            FactionDialogueCatalog::create(manifestId, {}, {}).value()).value();
        auto worldState = host->environment()->advance(host->environment()->initialize(baseWorld), id<ServerTick>(1));
        uint64_t tick = 2, cmdSeq = 1;
        host->service().synchronizeCells(authority);

        const auto stepTick = [&](std::unique_ptr<PreparedNativeInventory> cmd = {},
            std::span<const ServerCommandProposal> controls = {},
            std::vector<ReliableCombatEventBatch>* outEvents = nullptr) {
            const auto nextWorld = host->environment()->advance(worldState, id<ServerTick>(tick));
            auto step = host->service().prepareNativePlayerTick(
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
            LocomotionIntent intent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0), {}, {}, ctrl);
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
}

int main(int argc, char** argv)
{
    try
    {
        require(argc == 4 || argc == 5, "Usage: exploration_tests NEW_SCRATCH REGION_FIXTURE_CONFIG SETTINGS [2p|3p|scale|lua|seyda-auto|tr-auto|seyda-party|tr-party|open-world|open-world-east|open-world-m6|combat-swings]");
        const auto scratch = std::filesystem::absolute(argv[1]);
        const auto config = std::filesystem::absolute(argv[2]);
        const auto settings = std::filesystem::absolute(argv[3]);
        const std::string_view filter = argc == 5 ? std::string_view(argv[4]) : std::string_view("all");
        if (filter == "all" || filter == "2p") check(scratch, config, settings);
        if (filter == "all" || filter == "3p") checkThreePlayers(scratch / "three-players", config, settings);
        if (filter == "all" || filter == "scale") checkWorldScaleResidency(scratch / "scale-world", config, settings);
        if (filter == "all" || filter == "lua") checkLiveHostLua(scratch / "live-lua", config, settings);
        if (filter == "seyda-auto") checkSeydaAuto(scratch / "seyda-auto", config, settings);
        if (filter == "seyda-greetings") checkSeydaAuto(scratch / "seyda-greetings", config, settings, true);
        if (filter == "tr-auto") checkTrAuto(scratch / "tr-auto", config, settings);
        if (filter == "seyda-party") checkSeydaParty(scratch / "seyda-party", config, settings);
        if (filter == "tr-party") checkTrParty(scratch / "tr-party", config, settings);
        if (filter == "open-world") checkOpenWorldSparsePersistence(scratch / "open-world", config, settings);
        if (filter == "open-world-east") checkOpenWorldEastTransition(scratch / "open-world-east", config, settings);
        if (filter == "open-world-m6") checkOpenWorldM6(scratch / "open-world-m6", config, settings);
        if (filter == "combat-swings") checkCombatSwings(scratch / "combat-swings", config, settings);
        return 0;
    }
    catch (const std::exception& error) { std::cerr << "FAIL exploration-host: " << error.what() << '\n'; return 1; }
}
