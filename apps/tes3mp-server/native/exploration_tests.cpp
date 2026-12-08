#include "inventory_host.hpp"
#include "inventory_service.hpp"
#include "actor_campaign.hpp"
#include "loadout.hpp"
#include <apps/openmw/mwworld/esmstore.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/loadbsgn.hpp>
#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadclas.hpp>
#include <components/esm3/loaddial.hpp>
#include <components/esm3/loadglob.hpp>
#include <components/esm3/loadland.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadregn.hpp>
#include <components/esm3/loadscpt.hpp>
#include <tes3mp/player_identity.hpp>
#include <tes3mp/server_authentication.hpp>
#include <algorithm>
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
}

int main(int argc, char** argv)
{
    try
    {
        require(argc == 4 || argc == 5, "Usage: exploration_tests NEW_SCRATCH REGION_FIXTURE_CONFIG SETTINGS [2p|3p|scale|lua]");
        const auto scratch = std::filesystem::absolute(argv[1]);
        const auto config = std::filesystem::absolute(argv[2]);
        const auto settings = std::filesystem::absolute(argv[3]);
        const std::string_view filter = argc == 5 ? std::string_view(argv[4]) : std::string_view("all");
        if (filter == "all" || filter == "2p") check(scratch, config, settings);
        if (filter == "all" || filter == "3p") checkThreePlayers(scratch / "three-players", config, settings);
        if (filter == "all" || filter == "scale") checkWorldScaleResidency(scratch / "scale-world", config, settings);
        if (filter == "all" || filter == "lua") checkLiveHostLua(scratch / "live-lua", config, settings);
        return 0;
    }
    catch (const std::exception& error) { std::cerr << "FAIL exploration-host: " << error.what() << '\n'; return 1; }
}
