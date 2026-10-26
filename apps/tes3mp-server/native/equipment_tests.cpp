#include "equipment_tests.hpp"
#include <apps/openmw/mwscript/itemlocals.hpp>
#include <apps/openmw/mwscript/compilercontext.hpp>
#include <apps/openmw/mwscript/scriptmanagerimp.hpp>
#include "equipment_codec.hpp"
#include "equipment_runtime.hpp"
#include "equipment_file.hpp"
#include "test_allocations.hpp"

#include <bit>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>

#include <apps/openmw/mwclass/classes.hpp>
#include <apps/openmw/mwmechanics/npcstats.hpp>
#include <apps/openmw/mwmechanics/autocalcspell.hpp>
#include <apps/openmw/mwmechanics/spellutil.hpp>
#include <apps/openmw/mwworld/class.hpp>
#include <apps/openmw/mwworld/customdata.hpp>
#include <apps/openmw/mwworld/esmstore.hpp>
#include <apps/openmw/mwworld/inventorystore.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <apps/openmw/mwworld/plainequipment.hpp>
#include <apps/openmw/mwworld/worldmodel.hpp>
#include <components/compiler/locals.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/loadcont.hpp>
#include <components/esm3/loadench.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadscpt.hpp>
#include <components/esm3/objectstate.hpp>
#include <components/esm3/readerscache.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>

namespace MWWorld::Testing
{
    using namespace TES3MP::Native;
    namespace
    {
        void require(bool condition, const char* message)
        {
            if (!condition)
                throw std::runtime_error(message);
        }

        struct EquipmentScratch
        {
            std::filesystem::path mPath;
            explicit EquipmentScratch(const std::filesystem::path& path)
                : mPath(path)
            {
                require(std::filesystem::create_directory(mPath), "equipment scratch directory already exists");
            }
            ~EquipmentScratch()
            {
                std::error_code ignored;
                std::filesystem::remove_all(mPath, ignored);
            }
        };

        EquipmentBytes equipmentFileBytes(const std::filesystem::path& path)
        {
            EquipmentBytes bytes;
            FileFaults faults;
            require(readEquipmentFile(path, bytes, faults) == FileReadResult::Read,
                "equipment file reopen failed");
            return bytes;
        }

        void writeEquipmentInput(const std::filesystem::path& path, std::span<const char> bytes)
        {
            std::ofstream stream(path, std::ios::binary | std::ios::trunc);
            stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            stream.close();
            require(!stream.fail(), "equipment input fixture write failed");
        }
    }

    struct EquipmentContentFixture
    {
        ESMStore mContentStore;
        ESM::ReadersCache mReaders;
        WorldModel mWorldService{ mContentStore, mReaders, 1 };
        LocalScripts mScriptService{ mContentStore };
        EquipmentContentFixture()
        {
            ESM::NPC npc;
            npc.blank();
            npc.mId = ESM::RefId::stringRefId("equipment_actor");
            ESM::Race race;
            race.blank();
            race.mId = ESM::RefId::stringRefId("equipment_plain_race");
            mContentStore.insertStatic(race);
            npc.mRace = race.mId;
            mContentStore.insertStatic(npc);
            ESM::Clothing shirt;
            shirt.blank();
            shirt.mId = ESM::RefId::stringRefId("equipment_shirt");
            shirt.mData.mType = ESM::Clothing::Shirt;
            mContentStore.insertStatic(shirt);
            ESM::Container container;
            container.blank();
            container.mId = ESM::RefId::stringRefId("equipment_container");
            mContentStore.insertStatic(container);
        }
    };

    // Synthetic content/state and adversarial access only. The base runtime is
    // the sole implementation of commands, durable installation and restart.
    class PlainEquipmentFixture : private EquipmentContentFixture, public EquipmentRuntime
    {
    public:
        std::vector<std::string> mEvents;
        Listener mListener;
        ESMStore& mStore = mContentStore;
        static void checkDoorSession(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            EquipmentContentFixture content;
            ESM::Door base; base.blank(); base.mId = ESM::RefId::stringRefId("session_door");
            content.mContentStore.insertStatic(base);
            ESM::CellRef door; door.blank(); door.mRefID = base.mId; door.mRefNum = {17, 0};
            door.mPos.rot[2] = .4f;
            const auto actor = ESM::RefId::stringRefId("equipment_actor");
            const auto shirt = ESM::RefId::stringRefId("equipment_shirt");
            const auto container = ESM::RefId::stringRefId("equipment_container");
            const std::array<EquipmentActorBinding, 2> actors{{{actor, shirt, 3}, {actor, shirt, 5}}};
            const std::vector<EquipmentContainerBinding> containers{{container, {}}};
            EquipmentRuntime runtime(content.mContentStore, content.mWorldService, content.mScriptService,
                "door-session", {1, 2, 3}, actors, {}, nullptr, {}, true, containers, 1, 0,
                std::vector<ESM::CellRef>{}, door);
            // Synthetic fixture only: native activation is not a production
            // transaction yet. Persist a partial opening through the real session.
            const auto& motion = runtime.mDoorBinding->door();
            auto state = motion.advance(motion.activate(*runtime.mDoorState).mState, .25f,
                [](const auto&, float) { return false; }).mState;
            runtime.mDoorState = std::make_shared<const ESM::DoorState>(state);
            EquipmentBytes before;
            runtime.encodeSession({{runtime.installedValues(0), runtime.installedValues(1)},
                content.mWorldService.getPtrRegistryRevision()}, before);
            EquipmentFileSink file(scratch / "session.bin", true);
            FileFaults faults;
            require(file.writeSessionImage(before, faults) == PersistenceResult::Accepted, "Door session initial write failed");
            EquipmentFileCommitter durability(file, faults);
            const auto command = runtime.containerCommand(0, true, runtime.command(0, true).mItem, 2);
            auto transfer = runtime.prepare({command.mInitiator}, command);
            const auto oldRevision = content.mWorldService.getPtrRegistryRevision();
            const auto* oldDoor = runtime.mDoorState.get();
            EquipmentBytes accepted = before;
            std::unique_ptr<const InventoryTransferSuccess> success;
            faults = {FileFault::Flush};
            require(runtime.commit(transfer, durability, success, accepted) == PersistenceResult::Rejected
                && !success && accepted == before && runtime.mDoorState.get() == oldDoor
                && content.mWorldService.getPtrRegistryRevision() == oldRevision
                && equipmentFileBytes(scratch / "session.bin") == before,
                "Rejected inventory commit changed coherent door session");
            faults = {};
            require(runtime.commit(transfer, durability, success, accepted) == PersistenceResult::Accepted,
                "Door-bearing inventory session did not commit");
            const auto persisted = equipmentFileBytes(scratch / "session.bin");
            require(persisted == accepted && runtime.mDoorState.get() == oldDoor,
                "Inventory commit changed door state or durable image");
            EquipmentContentFixture fresh;
            fresh.mContentStore.insertStatic(base);
            EquipmentRuntime recovered(fresh.mContentStore, fresh.mWorldService, fresh.mScriptService,
                "door-session", {1, 2, 3}, actors, {}, nullptr, 2, true, containers, 1, 0,
                std::vector<ESM::CellRef>{}, door);
            const std::array references{actor, shirt};
            std::unique_ptr<const EquipmentSessionValues> output;
            EquipmentBytes recoveredBytes{'k'};
            auto bad = persisted; bad.back() = char(255);
            const auto freshRevision = fresh.mWorldService.getPtrRegistryRevision();
            bool failed = false;
            try { recovered.restoreSession(bad, references, output, recoveredBytes); }
            catch (const std::invalid_argument&) { failed = true; }
            require(failed && !output && recoveredBytes == EquipmentBytes{'k'} && !recovered.mDoorState
                && recovered.installedValues(0).mObjects.empty() && recovered.installedValues(2).mObjects.empty()
                && fresh.mWorldService.getPtrRegistryRevision() == freshRevision,
                "Corrupt door recovery partially installed owners or output");
            require(recovered.restartSession(scratch / "session.bin", references, output, recoveredBytes, faults) == FileReadResult::Read,
                "Door session restart failed");
            require(recoveredBytes == persisted && output->mDoor && recovered.mDoorState
                && recovered.mDoorState->mPosition == state.mPosition && recovered.mDoorState->mDoorState == 1
                && recovered.installedValues(0).mObjects.front().mRef.mCount == 1
                && recovered.installedValues(2).mObjects.front().mRef.mCount == 2,
                "Restart lost partial door motion or refilled transferred inventories");
            auto continued = motion.advance(*recovered.mDoorState, .25f, [](const auto&, float) { return false; });
            require(continued.mState.mPosition == motion.advance(state, .25f, [](const auto&, float) { return false; }).mState.mPosition,
                "Restored door motion diverged");
            const auto equipCommand = recovered.command(1, true);
            auto equip = recovered.prepare({equipCommand.mActor}, equipCommand);
            std::unique_ptr<const EquipmentSuccess> equipped;
            require(recovered.commit(equip, durability, equipped, recoveredBytes) == PersistenceResult::Accepted,
                "Equipment continuation lost door session");
            // World membership changes use the same session encoder too.
            const auto item = recovered.command(0, true).mItem;
            auto drop = recovered.prepareWorldTransfer(0, item, 1, false, {}, fresh.mWorldService.getPtrRegistryRevision());
            require(recovered.commit(drop, durability, recoveredBytes) == PersistenceResult::Accepted,
                "World-item continuation lost door session");
            EquipmentContentFixture last;
            last.mContentStore.insertStatic(base);
            EquipmentRuntime restarted(last.mContentStore, last.mWorldService, last.mScriptService,
                "door-session", {1, 2, 3}, actors, {}, nullptr, 2, true, containers, 1, 0,
                std::vector<ESM::CellRef>{}, door);
            restarted.restoreSession(recoveredBytes, references, output, accepted);
            require(restarted.mDoorState->mPosition == state.mPosition && restarted.mDoorState->mDoorState == 1
                && restarted.mWorldItems->mObjects.size() == 1
                && std::ranges::all_of(restarted.installedValues(0).mObjects, [](const auto& item) { return item.mRef.mCount == 0; }),
                "Second restart lost door, equipment or world membership");
            const auto unequipCommand = restarted.command(1, false);
            auto uncertain = restarted.prepare({unequipCommand.mActor}, unequipCommand);
            const auto retainedBytes = accepted;
            faults = {FileFault::AfterReplace};
            require(restarted.commit(uncertain, durability, equipped, accepted) == PersistenceResult::Uncertain
                && restarted.mFailedClosed && accepted == retainedBytes
                && restarted.mDoorState->mPosition == state.mPosition,
                "Uncertain door-bearing session did not preserve state and fail closed");
            std::cout << "door session: inventory/equipment/world-item commits, safe write rejection, atomic corrupt recovery/retry, partial-motion restart, uncertain-write closure\n";
        }
        static void checkPreparedContainer(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            EquipmentContentFixture content;
            const auto base = ESM::RefId::stringRefId("equipment_actor");
            const auto shirt = ESM::RefId::stringRefId("equipment_shirt");
            const auto container = ESM::RefId::stringRefId("equipment_container");
            EquipmentRuntime runtime(content.mContentStore, content.mWorldService, content.mScriptService,
                "synthetic-prepared-1", { 1, 2, 3 }, {{{ base, shirt, 3 }, { base, shirt, -5 }}},
                {}, nullptr, {}, true, container);
            const auto before = runtime.installedValues(0), other = runtime.installedValues(1);
            const auto command = runtime.containerCommand(0, true, runtime.command(0, true).mItem, 2);
            auto first = runtime.prepare({ command.mInitiator }, command);
            auto stale = runtime.prepare({ command.mInitiator }, command);
            require(EquipmentRuntime::sameValues(before, runtime.installedValues(0))
                && EquipmentRuntime::sameValues(other, runtime.installedValues(1))
                && runtime.installedValues(2).mObjects.empty() && !first.image().empty(),
                "Detached transfer preparation changed live state");
            EquipmentFileSink file(scratch / "session.bin", true);
            FileFaults faults{ FileFault::Flush };
            EquipmentFileCommitter durability(file, faults);
            std::unique_ptr<const InventoryTransferSuccess> success;
            EquipmentBytes bytes;
            require(runtime.commit(first, durability, success, bytes) == PersistenceResult::Rejected
                && !success && bytes.empty() && first.candidate().mSourceCount == 1
                && EquipmentRuntime::sameValues(before, runtime.installedValues(0)),
                "Rejected preparation did not preserve live state and retry");
            faults = {};
            require(runtime.commit(first, durability, success, bytes) == PersistenceResult::Accepted
                && success->mSourceCount == 1 && success->mDestinationCount == 2,
                "Prepared transfer did not commit through the file service");
            const auto accepted = *success;
            const auto writes = faults.mWrites;
            for (auto* rejected : { &first, &stale })
            {
                bool failed = false;
                try { runtime.commit(*rejected, durability, success, bytes); }
                catch (const std::invalid_argument&) { failed = true; }
                require(failed && faults.mWrites == writes && *success == accepted,
                    "Consumed/stale preparation reached durability or changed publication");
            }
            const auto take = runtime.containerCommand(1, false, success->mDestinationItem, 1);
            auto next = runtime.prepare({ take.mInitiator }, take);
            require(runtime.commit(next, durability, success, bytes) == PersistenceResult::Accepted
                && success->mSourceCount == 1 && success->mDestinationCount == -6,
                "Other actor could not continue after prepared commit");
            std::cout << "prepared container: isolated preparation, safe retry, consumed/stale rejection, other actor continuation\n";
        }
        static void checkTransferPreparation(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            EquipmentContentFixture content;
            const auto base = ESM::RefId::stringRefId("equipment_actor");
            const auto shirt = ESM::RefId::stringRefId("equipment_shirt");
            EquipmentRuntime runtime(content.mContentStore, content.mWorldService, content.mScriptService,
                "synthetic-connected-1", { 1, 2, 3 }, {{{ base, shirt, 3 }, { base, shirt, -5 }}});
            const auto before = runtime.installedValues(0);
            const auto other = runtime.installedValues(1);
            auto pair = PreparedPlainEquipment::prepareTransfer(
                { ContainerStoreResolution(runtime.mInventories[0], runtime.mActors[0]->getPtr()),
                    ContainerStoreResolution(runtime.mInventories[1], runtime.mActors[1]->getPtr()) },
                runtime.mItems[0], runtime.mItems[0].getCellRef().getRefNum(),
                content.mWorldService.getPtrRegistryRevision(), 2,
                { runtime.preparationContext(0), runtime.preparationContext(1) });
            PlainEquipmentValues from, to;
            pair[0].exportValues(runtime.preparationContext(0), from);
            pair[1].exportValues(runtime.preparationContext(1), to);
            require(from.mObjects[0].mRef.mCount == 1 && to.mObjects[0].mRef.mCount == -7,
                "Protected shirt transfer did not preserve stock signed stack counts");
            require(to.mObjects[0].mRef.mRefNum == other.mObjects[0].mRef.mRefNum
                && EquipmentRuntime::sameValues(before, runtime.installedValues(0))
                && EquipmentRuntime::sameValues(other, runtime.installedValues(1)),
                "Protected shirt transfer changed live state or stacking identity");
            std::cout << "protected shirt transfer: 3/-5 -> 1/-7; live actors unchanged\n";
        }

        static void checkQuestTransferGuards()
        {
            EquipmentContentFixture content;
            ESM::Script script; script.blank(); script.mId = ESM::RefId::stringRefId("CharGen_ring_keley");
            script.mScriptText = "begin CharGen_ring_keley\nshort OnPCEquip\nshort PCSkipEquip\nend";
            content.mContentStore.insertStatic(script);
            ESM::Clothing ring; ring.blank(); ring.mId = ESM::RefId::stringRefId("quest_transfer_ring");
            ring.mData.mType = ESM::Clothing::Ring; ring.mScript = script.mId;
            content.mContentStore.insertStatic(ring);
            auto container = *content.mContentStore.get<ESM::Container>().find(
                ESM::RefId::stringRefId("equipment_container"));
            container.mId = ESM::RefId::stringRefId("quest_transfer_container");
            container.mInventory.mList = {{1, ring.mId}, {2, ESM::RefId::stringRefId("equipment_shirt")}};
            content.mContentStore.insertStatic(container);
            MWScript::CompilerContext compiler(MWScript::CompilerContext::Type_Full);
            MWScript::ScriptManager declarations(content.mContentStore, compiler, 1);
            auto locals = std::make_shared<const EquipmentScriptLocals>(content.mContentStore, script.mId, declarations);
            const auto actor = ESM::RefId::stringRefId("equipment_actor");
            const auto shirt = ESM::RefId::stringRefId("equipment_shirt");
            EquipmentRuntime runtime(content.mContentStore, content.mWorldService, content.mScriptService,
                "quest-transfer-guards", {1, 2, 3}, {{{actor, shirt, 1}, {actor, shirt, 1}}},
                locals, &declarations, {}, true, container.mId);
            const auto& storage = runtime.storage(2);
            const auto source = std::find_if(storage.begin(), storage.end(),
                [&](const auto& item) { return item.getCellRef().getRefId() == ring.mId; });
            require(source != storage.end(), "Quest transfer fixture has no source ring");
            const auto identity = EquipmentRuntime::ownedId(source->getCellRef().getRefNum());
            const std::array before{runtime.installedValues(0), runtime.installedValues(1), runtime.installedValues(2)};
            const auto registry = content.mWorldService.snapshotPtrRegistry();
            for (size_t player : {0u, 1u})
                for (bool takeAll : {false, true})
                {
                    auto command = runtime.containerCommand(player, false, identity, 1);
                    command.mTakeAll = takeAll;
                    bool rejected = false;
                    try { (void)runtime.prepare({command.mInitiator}, command); }
                    catch (const std::invalid_argument&) { rejected = true; }
                    require(rejected && content.mWorldService.snapshotPtrRegistry() == registry
                        && EquipmentRuntime::sameValues(before[0], runtime.installedValues(0))
                        && EquipmentRuntime::sameValues(before[1], runtime.installedValues(1))
                        && EquipmentRuntime::sameValues(before[2], runtime.installedValues(2)),
                        "Unreceipted quest take/Take All mutated owners or renewed an acquisition right");
                }
            ManualRef incoming(content.mContentStore, ring.mId);
            auto carried = *runtime.mInventories[0].addNewStack(incoming.getPtr(), 1);
            carried.getRefData().setLocals(script, declarations);
            content.mWorldService.registerPtr(carried);
            const auto beforeUnequip = runtime.installedValues(0);
            const auto carriedRegistry = content.mWorldService.snapshotPtrRegistry();
            EquipmentCommand consume{EquipmentRuntime::ownedId(runtime.ownerPtr(0).getCellRef().getRefNum()),
                EquipmentRuntime::ownedId(carried.getCellRef().getRefNum()),
                content.mWorldService.getPtrRegistryRevision(), EquipmentRequestedState::Unequipped,
                InventoryStore::Slot_Helmet};
            bool rejected = false;
            try { (void)runtime.prepare(EquipmentCaller{consume.mActor}, consume); }
            catch (const std::invalid_argument&) { rejected = true; }
            require(rejected && EquipmentRuntime::sameValues(beforeUnequip, runtime.installedValues(0))
                && content.mWorldService.snapshotPtrRegistry() == carriedRegistry,
                "Wrong-slot unequip consumed a quest ring outside an authoritative script transaction");
            std::cout << "quest transfer: individual take, mixed Take All and wrong-slot consumption reject without mutation\n";
        }

        static void checkConnected(const std::filesystem::path& scratch, bool shared = false)
        {
            EquipmentScratch directory(scratch);
            EquipmentContentFixture content;
            const auto container = shared ? ESM::RefId::stringRefId("equipment_container") : ESM::RefId{};
            const auto base = ESM::RefId::stringRefId("equipment_actor");
            const auto shirt = ESM::RefId::stringRefId("equipment_shirt");
            const std::array<EquipmentActorBinding, 2> actors{{ { base, shirt, 3 }, { base, shirt, -5 } }};
            const auto path = scratch / "session.bin";
            EquipmentBytes bytes;
            FileFaults faults;
            std::array<PlainEquipmentValues, 2> committed;
            InventoryInstanceId received, sharedItem;
            PlainEquipmentValues committedContainer;
            uint64_t revision = 0;
            {
                WorldModel world(content.mContentStore, content.mReaders, 1);
                LocalScripts scripts(content.mContentStore);
                EquipmentRuntime runtime(content.mContentStore, world, scripts, "synthetic-connected-1",
                    { 1, 2, 3 }, actors, {}, nullptr, {}, true, container);
                EquipmentFileSink sink(path, true);
                const auto before = runtime.installedValues(0), other = runtime.installedValues(1);
                auto command = runtime.transferCommand(0, runtime.command(0, true).mItem, 2);
                if (shared) command = runtime.containerCommand(0, true, command.mItem, 2);
                const auto beforeContainer = shared ? runtime.installedValues(2) : PlainEquipmentValues{};
                std::unique_ptr<const InventoryTransferSuccess> transferred;
                for (int test = 0; test < (shared ? 8 : 6); ++test)
                {
                    auto wrong = command;
                    auto caller = InventoryTransferCaller{ command.mInitiator };
                    if (test == 0) caller.mInitiator = command.mDestinationOwner;
                    if (test == 1) --wrong.mExpectedRevision;
                    if (test == 2) wrong.mItem = runtime.command(1, true).mItem;
                    if (test == 3) wrong.mQuantity = 0;
                    if (test == 4) wrong.mQuantity = 4;
                    if (test == 5) wrong.mDestinationOwner = command.mSourceOwner;
                    if (test == 6) wrong.mInitiator = caller.mInitiator = runtime.command(1, true).mActor;
                    if (test == 7) wrong.mInitiator = caller.mInitiator = command.mDestinationOwner;
                    bool rejected = false;
                    try { runtime.execute(caller, wrong, sink, transferred, bytes, faults); }
                    catch (const std::invalid_argument&) { rejected = true; }
                    require(rejected && !transferred && bytes.empty() && !std::filesystem::exists(path)
                        && EquipmentRuntime::sameValues(before, runtime.installedValues(0))
                        && EquipmentRuntime::sameValues(other, runtime.installedValues(1))
                        && (!shared || EquipmentRuntime::sameValues(beforeContainer, runtime.installedValues(2))),
                        "Connected transfer command guard was not atomic");
                }
                Allocations::Trace trace;
                PersistenceResult result;
                {
                    Allocations::Observe observe(trace);
                    result = runtime.execute({ command.mInitiator }, command, sink, transferred, bytes, faults);
                }
                require(result == PersistenceResult::Accepted && transferred->mSourceCount == 1
                    && transferred->mDestinationCount == (shared ? 2 : -7), "Connected transfer failed");
                require(trace.allocations(Allocations::Phase::Installation) == 0
                    && trace.allocations(Allocations::Phase::Publication) == 0,
                    "Connected install/publication allocated after durability");
                if (shared)
                {
                    auto unchangedOther = other;
                    unchangedOther.mLastGenerated = world.getLastGeneratedRefNum();
                    require(typeid(*runtime.mContainers[0]->mStore) == typeid(ContainerStore)
                        && EquipmentRuntime::sameValues(unchangedOther, runtime.installedValues(1)),
                        "Drop changed the other actor or used an inventory as the container");
                    sharedItem = transferred->mDestinationItem;
                    const auto take = runtime.containerCommand(1, false, sharedItem, 1);
                    require(runtime.execute({ take.mInitiator }, take, sink, transferred, bytes, faults) == PersistenceResult::Accepted
                        && transferred->mSourceCount == 1 && transferred->mDestinationCount == -6,
                        "Shared take failed stock signed stacking");
                    const auto* priorResult = transferred.get();
                    const auto priorBytes = bytes;
                    bool rejected = false;
                    try { runtime.execute({ take.mInitiator }, take, sink, transferred, bytes, faults); }
                    catch (const std::invalid_argument&) { rejected = true; }
                    require(rejected && priorResult == transferred.get() && bytes == priorBytes
                        && runtime.mContainers[0]->mStore->count(shirt) == 1, "Stale container contention duplicated a take");
                }
                received = transferred->mDestinationItem;
                std::unique_ptr<const EquipmentSuccess> equipped;
                auto equip = runtime.command(1, true);
                equip.mItem = received;
                require(runtime.execute({ equip.mActor }, equip, sink, equipped, bytes, faults) == PersistenceResult::Accepted
                    && equipped->mShirt == received, "Recipient did not equip transferred identity");
                const auto donor = runtime.command(0, true);
                require(runtime.execute({ donor.mActor }, donor, sink, equipped, bytes, faults) == PersistenceResult::Accepted,
                    "Donor could not continue through same owner");
                committed = { runtime.installedValues(0), runtime.installedValues(1) };
                if (shared) committedContainer = runtime.installedValues(2);
                revision = world.getPtrRegistryRevision();
                require(committed[0].mSlots[InventoryStore::Slot_Shirt].isSet() && committed[1].mSlots[InventoryStore::Slot_Shirt].isSet(), "Connected actors were not both equipped");
                // Per-actor persistence cannot fork a connected session.
                EquipmentFileSink wrongSink(scratch / "actor.bin");
                bool rejected = false;
                const auto unequip = runtime.command(0, false);
                try { runtime.execute({ unequip.mActor }, unequip, wrongSink, equipped, bytes, faults); }
                catch (const std::invalid_argument&) { rejected = true; }
                require(rejected && !std::filesystem::exists(scratch / "actor.bin"), "Connected runtime accepted a separate actor file");
            }
            WorldModel world(content.mContentStore, content.mReaders, 1);
            LocalScripts scripts(content.mContentStore);
            EquipmentRuntime fresh(content.mContentStore, world, scripts, "synthetic-connected-1", { 1, 2, 3 },
                actors, {}, nullptr, 2, true, container);
            std::unique_ptr<const EquipmentSessionValues> restored;
            EquipmentBytes accepted;
            const std::array ids{ base, shirt };
            if (shared)
            {
                const auto envelope = fresh.expectedEnvelope(committedContainer.mActor);
                const EquipmentBindings binding{ envelope, content.mContentStore, ids, {} };
                const auto registry = world.snapshotPtrRegistry();
                for (bool slot : { false, true })
                {
                    auto wrong = committedContainer;
                    if (slot) wrong.mSlots[InventoryStore::Slot_Shirt] = wrong.mObjects[0].mRef.mRefNum;
                    else wrong.mObjects[0].mRef.mRefNum = committed[0].mObjects[0].mRef.mRefNum;
                    EquipmentBytes original, corrupted;
                    encodeEquipment(committedContainer, binding, original);
                    encodeEquipment(wrong, binding, corrupted);
                    require(original.size() == corrupted.size(), "Shared corruption fixture changed frame lengths");
                    auto broken = bytes;
                    std::copy(corrupted.begin(), corrupted.end(), broken.end() - corrupted.size());
                    writeEquipmentInput(scratch / "broken.bin", broken);
                    bool rejected = false;
                    try { fresh.restartSession(scratch / "broken.bin", ids, restored, accepted, faults); }
                    catch (const std::invalid_argument&) { rejected = true; }
                    require(rejected && !restored && accepted.empty() && world.snapshotPtrRegistry() == registry
                        && fresh.mContainers[0]->mStore->begin() == fresh.mContainers[0]->mStore->end(),
                        "Shared recovery accepted duplicate identity/slot or partially installed");
                }
            }
            require(fresh.restartSession(path, ids, restored, accepted, faults) == FileReadResult::Read
                && accepted == bytes && restored->mRevision == revision, "Connected fresh pair recovery failed");
            for (size_t i = 0; i < 2; ++i)
                require(EquipmentRuntime::sameValues(committed[i], fresh.installedValues(i))
                    && fresh.mActorEffects[i].mListener.mCalls == 0 && fresh.mActorEffects[i].mNotifications.empty(),
                    "Pair recovery lost a committed actor or replayed effects");
            if (shared) require(!restored->mContainers.empty()
                && EquipmentRuntime::sameValues(committedContainer, fresh.installedValues(2))
                && fresh.mContainers[0]->mEffects.mListener.mCalls == 0 && fresh.mContainers[0]->mEffects.mNotifications.empty(),
                "Shared recovery lost container state or replayed effects");
            EquipmentFileSink sink(path, true);
            std::unique_ptr<const EquipmentSuccess> equipped;
            for (size_t i = 0; i < 2; ++i)
            {
                const auto command = fresh.command(i, false);
                require(fresh.execute({ command.mActor }, command, sink, equipped, bytes, faults) == PersistenceResult::Accepted,
                    "Recovered actor could not continue");
            }
            auto command = fresh.transferCommand(1, fresh.command(1, true).mItem, 1);
            if (shared) command = fresh.containerCommand(0, false, sharedItem, 1);
            std::unique_ptr<const InventoryTransferSuccess> transferred;
            require(fresh.execute({ command.mInitiator }, command, sink, transferred, bytes, faults) == PersistenceResult::Accepted
                && transferred->mSourceCount == (shared ? 0 : -6) && transferred->mDestinationCount == 2,
                "Recovered return transfer lost or duplicated committed items");
            if (shared)
            {
                require(fresh.mContainers[0]->mStore->count(shirt) == 0 && fresh.mInventories[0].count(shirt) == 2
                    && fresh.mInventories[1].count(shirt) == 6, "Shared recovery lost or duplicated shirts");
                for (size_t i = 0; i < 2; ++i)
                {
                    const auto equip = fresh.command(i, true);
                    require(fresh.execute({ equip.mActor }, equip, sink, equipped, bytes, faults) == PersistenceResult::Accepted,
                        "Both actors could not equip again after recovered take");
                }
                std::cout << "shared container: drop 2 -> take 1 -> both equip -> fresh three-owner recovery"
                             " -> both unequip -> take remaining -> both equip; total=8; 9 command/2 recovery guards\n";
            }
            else std::cout << "connected runtime: transfer -> recipient equip -> donor equip -> destroyed-owner pair recovery"
                         " -> both unequip -> return transfer; 6 atomic guards; no install/publication allocations\n";
        }

        static void checkConnectedRecovery(const std::filesystem::path& scratch, bool shared = false)
        {
            EquipmentScratch directory(scratch);
            EquipmentContentFixture content;
            const auto container = shared ? ESM::RefId::stringRefId("equipment_container") : ESM::RefId{};
            const auto base = ESM::RefId::stringRefId("equipment_actor");
            const auto shirt = ESM::RefId::stringRefId("equipment_shirt");
            const std::array<EquipmentActorBinding, 2> actors{{ { base, shirt, 3 }, { base, shirt, -1 } }};
            const std::array ids{ base, shirt };
            size_t cases = 0;
            for (auto fail : { FileFault::None, FileFault::Write, FileFault::Flush, FileFault::Close,
                     FileFault::Replace, FileFault::ReplaceError, FileFault::AfterReplace, FileFault::Barrier })
            {
                const auto path = scratch / ("session-" + std::to_string(cases++) + ".bin");
                EquipmentBytes bytes;
                FileFaults faults;
                std::array<PlainEquipmentValues, 2> prior;
                {
                    WorldModel world(content.mContentStore, content.mReaders, 1);
                    LocalScripts scripts(content.mContentStore);
                    EquipmentRuntime runtime(content.mContentStore, world, scripts, "synthetic-connected-1", { 1, 2, 3 },
                        actors, {}, nullptr, {}, true, container);
                    EquipmentFileSink sink(path, true);
                    std::unique_ptr<const EquipmentSuccess> equipped;
                    const auto first = runtime.command(1, true);
                    require(runtime.execute({ first.mActor }, first, sink, equipped, bytes, faults) == PersistenceResult::Accepted,
                        "Connected recovery setup equip failed");
                    std::unique_ptr<const InventoryTransferSuccess> transferred;
                    auto command = runtime.transferCommand(0, runtime.command(0, true).mItem, 3);
                    if (shared)
                    {
                        const auto drop = runtime.containerCommand(0, true, command.mItem, 3);
                        require(runtime.execute({ drop.mInitiator }, drop, sink, transferred, bytes, faults) == PersistenceResult::Accepted,
                            "Shared recovery setup drop failed");
                        command = runtime.containerCommand(1, false, transferred->mDestinationItem, 3);
                        transferred.reset();
                    }
                    prior = { runtime.installedValues(0), runtime.installedValues(1) };
                    const auto beforeContainer = shared ? runtime.installedValues(2) : PlainEquipmentValues{};
                    const auto previousBytes = bytes;
                    const auto registry = world.snapshotPtrRegistry();
                    faults = { fail, 7 };
                    const auto outcome = runtime.execute({ command.mInitiator }, command, sink, transferred, bytes, faults);
                    if (fail == FileFault::None)
                    {
                        require(outcome == PersistenceResult::Accepted && transferred->mSourceCount == 0
                            && transferred->mDestinationCount == 3 && transferred->mDestinationItem != first.mItem,
                            "Full transfer stacked onto equipped recipient item");
                        auto next = runtime.command(1, true);
                        next.mItem = transferred->mDestinationItem;
                        faults = {};
                        require(runtime.execute({ next.mActor }, next, sink, equipped, bytes, faults) == PersistenceResult::Accepted
                            && equipped->mShirt == transferred->mDestinationItem,
                            "Full transfer recipient could not replace equipped shirt");
                    }
                    else
                    {
                        const bool uncertain = fail == FileFault::ReplaceError || fail == FileFault::AfterReplace || fail == FileFault::Barrier;
                        require(outcome == (uncertain ? PersistenceResult::Uncertain : PersistenceResult::Rejected)
                            && !transferred && bytes == previousBytes && world.snapshotPtrRegistry() == registry
                            && EquipmentRuntime::sameValues(prior[0], runtime.installedValues(0))
                            && EquipmentRuntime::sameValues(prior[1], runtime.installedValues(1))
                            && (!shared || EquipmentRuntime::sameValues(beforeContainer, runtime.installedValues(2))),
                            "Failed pair transfer mutated one actor, registry, bytes or success");
                        faults = {};
                        if (uncertain)
                        {
                            EquipmentFileSink replacement(path, true);
                            require(runtime.execute({ command.mInitiator }, command, replacement, transferred, bytes, faults)
                                == PersistenceResult::Uncertain && faults.mWrites == 0,
                                "Uncertain pair owner accepted a fresh sink retry");
                            const auto next = runtime.command(1, false);
                            require(runtime.execute({ next.mActor }, next, replacement, equipped, bytes, faults)
                                == PersistenceResult::Uncertain && faults.mWrites == 0,
                                "Uncertain pair owner did not block equipment on other actor");
                        }
                        else
                        {
                            require(equipmentFileBytes(path) == previousBytes, "Safe pair rejection changed durable image");
                            require(runtime.execute({ command.mInitiator }, command, sink, transferred, bytes, faults)
                                == PersistenceResult::Accepted, "Safe pair rejection did not permit retry");
                        }
                    }
                }
                WorldModel world(content.mContentStore, content.mReaders, 1);
                LocalScripts scripts(content.mContentStore);
                EquipmentRuntime fresh(content.mContentStore, world, scripts, "synthetic-connected-1", { 1, 2, 3 },
                    actors, {}, nullptr, 2, true, container);
                std::unique_ptr<const EquipmentSessionValues> restored;
                EquipmentBytes accepted;
                faults = {};
                require(fresh.restartSession(path, ids, restored, accepted, faults) == FileReadResult::Read,
                    "Failed pair transfer did not allow fresh recovery");
                const bool oldImage = fail == FileFault::ReplaceError;
                const auto total = [](const PlainEquipmentValues& actor) {
                    int count = 0;
                    for (const auto& object : actor.mObjects) count += std::abs(object.mRef.mCount);
                    return count;
                };
                require(total(restored->mActors[0]) == (!shared && oldImage ? 3 : 0)
                    && total(restored->mActors[1]) == (oldImage ? 1 : 4)
                    && (!shared || (!restored->mContainers.empty() && total(restored->mContainers[0]) == (oldImage ? 3 : 0))),
                    "Fresh recovery combined independently durable actors or lost/duplicated items");
                for (size_t actor = 0; actor < 2; ++actor)
                    require(fresh.mActorEffects[actor].mListener.mCalls == 0
                        && fresh.mActorEffects[actor].mNotifications.empty(), "Pair recovery replayed committed effects");
                EquipmentFileSink sink(path, true);
                std::unique_ptr<const EquipmentSuccess> equipped;
                const auto unequip = fresh.command(1, false);
                require(fresh.execute({ unequip.mActor }, unequip, sink, equipped, bytes, faults) == PersistenceResult::Accepted,
                    "Recovered recipient could not unequip");
                auto command = fresh.transferCommand(1, fresh.command(1, true).mItem, 1);
                std::unique_ptr<const InventoryTransferSuccess> transferred;
                if (shared)
                {
                    const auto drop = fresh.containerCommand(1, true, command.mItem, 1);
                    require(fresh.execute({ drop.mInitiator }, drop, sink, transferred, bytes, faults) == PersistenceResult::Accepted,
                        "Recovered actor could not drop into shared container");
                    command = fresh.containerCommand(0, false, transferred->mDestinationItem, 1);
                }
                require(fresh.execute({ command.mInitiator }, command, sink, transferred, bytes, faults) == PersistenceResult::Accepted,
                    "Recovered empty donor could not receive return transfer");
                const auto equip = fresh.command(0, true);
                require(fresh.execute({ equip.mActor }, equip, sink, equipped, bytes, faults) == PersistenceResult::Accepted
                    && total(fresh.installedValues(0)) + total(fresh.installedValues(1))
                        + (shared ? total(fresh.installedValues(2)) : 0) == 4,
                    "Recovered donor could not equip returned shirt without loss/duplication");
            }
            std::cout << (shared ? "shared container recovery: " : "connected pair recovery: ") << cases << " cases; full transfer, equipped-stack exclusion, safe retries,"
                         " uncertain closure, empty-donor return/equip; total conserved=4\n";
        }

        static void checkConnectedState(const std::filesystem::path& scratch, bool shared = false)
        {
            EquipmentScratch directory(scratch);
            PlainEquipmentFixture content;
            const auto container = shared ? ESM::RefId::stringRefId("equipment_container") : ESM::RefId{};
            content.enableLuck(false);
            content.enableScript();
            ESM::Clothing plain;
            plain.blank();
            plain.mId = ESM::RefId::stringRefId("connected_plain_shirt");
            plain.mData.mType = ESM::Clothing::Shirt;
            content.mStore.insertStatic(plain);
            const auto shirt = ESM::RefId::stringRefId("equipment_scripted_shirt");
            const std::array<EquipmentActorBinding, 2> actors{{
                { ESM::RefId::stringRefId("equipment_actor"), shirt, 1, true },
                { ESM::RefId::stringRefId("equipment_auto_npc"), shirt, -1, true } }};
            MWScript::CompilerContext compiler(MWScript::CompilerContext::Type_Full);
            MWScript::ScriptManager declarations(content.mStore, compiler, 1);
            const auto path = scratch / "session.bin";
            EquipmentBytes bytes;
            FileFaults faults;
            std::array<PlainEquipmentValues, 2> committed;
            {
                WorldModel world(content.mStore, content.mReaders, 1);
                LocalScripts scripts(content.mStore);
                EquipmentRuntime runtime(content.mStore, world, scripts, "synthetic-connected-1", { 1, 2, 3 },
                    actors, content.mScriptLocals, &declarations, {}, true, container);
                // Synthetic initial state only; all commands/install/restart use runtime code.
                ManualRef initial(content.mStore, plain.mId);
                auto item = *runtime.mInventories[0].addNewStack(initial.getPtr(), 2);
                world.registerPtr(item);
                const auto sourceItem = EquipmentRuntime::ownedId(item.getCellRef().getRefNum());
                for (size_t i = 0; i < 2; ++i)
                {
                    runtime.mItems[i].getRefData().getLocals().mLongs[0] = 123 + static_cast<int>(i);
                    runtime.mItems[i].getRefData().getLocals().mFloats[0] = 2.5f + i;
                    runtime.mNpcStats[i]->mStats.setMagicka({ 71.f + i, 5.f, 220.5f + i });
                }
                EquipmentFileSink file(path, true);
                std::unique_ptr<const EquipmentSuccess> success;
                for (size_t i = 0; i < 2; ++i)
                {
                    const auto command = runtime.command(i, true);
                    require(runtime.execute({ command.mActor }, command, file, success, bytes, faults) == PersistenceResult::Accepted,
                        "Connected scripted initial equip failed");
                }
                runtime.mItems[0].getRefData().getLocals().mShorts[1] = 1;
                const auto calls = runtime.mActorEffects[0].mListener.mCalls;
                const auto skip = runtime.command(0, true);
                require(runtime.execute({ skip.mActor }, skip, file, success, bytes, faults) == PersistenceResult::Accepted
                    && success->mSkipped && calls == runtime.mActorEffects[0].mListener.mCalls,
                    "Connected PCSkipEquip lost equipment or published a change");
                const std::array before{ runtime.installedValues(0), runtime.installedValues(1) };
                auto command = runtime.transferCommand(0, sourceItem, 1);
                std::unique_ptr<const InventoryTransferSuccess> transferred;
                if (shared)
                {
                    const auto drop = runtime.containerCommand(0, true, sourceItem, 1);
                    require(runtime.execute({ drop.mInitiator }, drop, file, transferred, bytes, faults) == PersistenceResult::Accepted,
                        "Plain drop beside scripted equipment failed");
                    command = runtime.containerCommand(1, false, transferred->mDestinationItem, 1);
                }
                require(runtime.execute({ command.mInitiator }, command, file, transferred, bytes, faults) == PersistenceResult::Accepted,
                    "Connected plain transfer beside scripted equipment failed");
                for (size_t i = 0; i < 2; ++i)
                {
                    const auto after = runtime.installedValues(i);
                    require(after.mNpcStats == before[i].mNpcStats
                        && EquipmentRuntime::sameObject(after.mObjects[0], before[i].mObjects[0]),
                        "Plain transfer changed equipped constant effect, unrelated stats or isolated locals");
                }
                auto equip = runtime.command(1, true);
                equip.mItem = transferred->mDestinationItem;
                require(runtime.execute({ equip.mActor }, equip, file, success, bytes, faults) == PersistenceResult::Accepted
                    && success->mLuck == std::optional{ std::array<float, 3>{ 72.f, 0.f, 0.f } },
                    "Recipient plain equip lost passive ability or retained removed shirt effect");
                committed = { runtime.installedValues(0), runtime.installedValues(1) };
            }
            auto ids = referenceIds(committed[0]);
            const auto otherIds = referenceIds(committed[1]);
            ids.insert(ids.end(), otherIds.begin(), otherIds.end());
            WorldModel world(content.mStore, content.mReaders, 1);
            LocalScripts scripts(content.mStore);
            EquipmentRuntime fresh(content.mStore, world, scripts, "synthetic-connected-1", { 1, 2, 3 },
                actors, content.mScriptLocals, &declarations, 2, true, container);
            const auto empty = world.snapshotPtrRegistry();
            std::unique_ptr<const EquipmentSessionValues> restored;
            EquipmentBytes accepted;
            // A truncated second actor cannot install the first actor.
            auto broken = bytes;
            broken.pop_back();
            writeEquipmentInput(scratch / "broken.bin", broken);
            bool rejected = false;
            try { fresh.restartSession(scratch / "broken.bin", ids, restored, accepted, faults); }
            catch (const std::invalid_argument&) { rejected = true; }
            require(rejected && !restored && accepted.empty() && world.snapshotPtrRegistry() == empty
                && fresh.mInventories[0].begin() == fresh.mInventories[0].end()
                && fresh.mInventories[1].begin() == fresh.mInventories[1].end(), "Broken pair recovery partially installed");
            Allocations::Trace trace;
            FileReadResult read;
            {
                Allocations::Observe observe(trace);
                read = fresh.restartSession(path, ids, restored, accepted, faults);
            }
            require(read == FileReadResult::Read && accepted == bytes
                && trace.allocations(Allocations::Phase::Installation) == 0
                && trace.allocations(Allocations::Phase::Publication) == 0,
                "Scripted pair recovery failed or allocated after installation began");
            for (size_t i = 0; i < 2; ++i)
                require(EquipmentRuntime::sameValues(fresh.installedValues(i), committed[i])
                    && fresh.mActorEffects[i].mListener.mCalls == 0,
                    "Scripted pair recovery lost initialized spells, passive ability, locals or unrelated stats");
            EquipmentFileSink file(path, true);
            std::unique_ptr<const EquipmentSuccess> success;
            for (size_t i = 0; i < 2; ++i)
            {
                const auto command = fresh.command(i, false);
                require(fresh.execute({ command.mActor }, command, file, success, bytes, faults) == PersistenceResult::Accepted,
                    "Recovered scripted/plain pair could not continue");
            }
            std::cout << (shared ? "shared drop/take: " : "pair transfer: ") << "connected plain transfer beside scripted shirts: PCSkipEquip, abilities, spells, unrelated stats,"
                         " isolated locals, exact pair recovery/continuation; truncated pair rejected atomically\n";
        }

        static void checkConnectedAllocations(const std::filesystem::path& scratch, bool shared = false)
        {
            using namespace Allocations;
            EquipmentScratch directory(scratch);
            EquipmentContentFixture content;
            const auto container = shared ? ESM::RefId::stringRefId("equipment_container") : ESM::RefId{};
            const auto base = ESM::RefId::stringRefId("equipment_actor");
            const auto shirt = ESM::RefId::stringRefId("equipment_shirt");
            const std::array<EquipmentActorBinding, 2> actors{{ { base, shirt, 3 }, { base, shirt, -1 } }};
            const std::array ids{ base, shirt };
            const auto path = scratch / "session.bin";
            size_t failures = 0;
            for (int operation = 0; operation < (shared ? 3 : 2); ++operation)
            {
                const bool recovery = operation == (shared ? 2 : 1);
                size_t allocations = 0;
                for (size_t fail = 0; fail <= allocations; ++fail)
                {
                    auto world = std::make_unique<WorldModel>(content.mContentStore, content.mReaders, 1);
                    LocalScripts scripts(content.mContentStore);
                    auto runtime = std::make_unique<EquipmentRuntime>(content.mContentStore, *world, scripts,
                        "synthetic-connected-1", std::array<unsigned char, 32>{ 1, 2, 3 }, actors,
                        nullptr, nullptr, std::optional<size_t>{}, true, container);
                    EquipmentFileSink sink(path, true);
                    EquipmentBytes bytes;
                    FileFaults faults;
                    std::unique_ptr<const EquipmentSuccess> equipped;
                    auto equip = runtime->command(1, true);
                    require(runtime->execute({ equip.mActor }, equip, sink, equipped, bytes, faults) == PersistenceResult::Accepted,
                        "Allocation pair setup equip failed");
                    auto command = runtime->transferCommand(0, runtime->command(0, true).mItem, 2);
                    std::unique_ptr<const InventoryTransferSuccess> transferred;
                    if (shared)
                    {
                        command = runtime->containerCommand(0, true, command.mItem, 3);
                        if (operation != 0)
                        {
                            require(runtime->execute({ command.mInitiator }, command, sink, transferred, bytes, faults)
                                == PersistenceResult::Accepted, "Allocation setup drop failed");
                            command = runtime->containerCommand(1, false, transferred->mDestinationItem, 2);
                        }
                    }
                    if (recovery)
                    {
                        require(runtime->execute({ command.mInitiator }, command, sink, transferred, bytes, faults)
                            == PersistenceResult::Accepted, "Allocation pair setup transfer failed");
                        equip = runtime->command(1, true);
                        equip.mItem = transferred->mDestinationItem;
                        require(runtime->execute({ equip.mActor }, equip, sink, equipped, bytes, faults) == PersistenceResult::Accepted,
                            "Allocation pair setup recipient equip failed");
                        runtime.reset();
                        world = std::make_unique<WorldModel>(content.mContentStore, content.mReaders, 1);
                        runtime = std::make_unique<EquipmentRuntime>(content.mContentStore, *world, scripts,
                            "synthetic-connected-1", std::array<unsigned char, 32>{ 1, 2, 3 }, actors,
                            nullptr, nullptr, std::optional<size_t>{ 2 }, true, container);
                    }
                    transferred.reset();
                    const auto before = std::array{ runtime->installedValues(0), runtime->installedValues(1) };
                    const auto beforeContainer = shared ? runtime->installedValues(2) : PlainEquipmentValues{};
                    const auto registry = world->snapshotPtrRegistry();
                    const auto persisted = bytes;
                    const auto* storage = bytes.data();
                    std::unique_ptr<const EquipmentSessionValues> restored;
                    faults = {};
                    bool caught = false;
                    Trace trace;
                    {
                        Observe observe(trace, fail);
                        try
                        {
                            if (recovery)
                            {
                                if (runtime->restartSession(path, ids, restored, bytes, faults) != FileReadResult::Read)
                                    throw std::runtime_error("Allocation pair read failure");
                            }
                            else if (runtime->execute({ command.mInitiator }, command, sink, transferred, bytes, faults)
                                != PersistenceResult::Accepted)
                                throw std::runtime_error("Allocation pair write failure");
                        }
                        catch (const std::bad_alloc&) { caught = true; }
                        if (!caught)
                        {
                            runtime.reset();
                            world.reset();
                            transferred.reset();
                            restored.reset();
                            EquipmentBytes{}.swap(bytes);
                        }
                    }
                    if (fail == 0) allocations = trace.mTotal;
                    require(trace.mOutstanding == 0 && trace.mTrackingOverflow == 0,
                        "Connected allocation cleanup retained owned state");
                    if (fail)
                    {
                        require(caught && !transferred && !restored && trace.mFailures == 1
                            && trace.visits(Phase::Installation) == 0 && trace.visits(Phase::Publication) == 0
                            && bytes == persisted && bytes.data() == storage && equipmentFileBytes(path) == persisted
                            && world->snapshotPtrRegistry() == registry
                            && EquipmentRuntime::sameValues(before[0], runtime->installedValues(0))
                            && EquipmentRuntime::sameValues(before[1], runtime->installedValues(1))
                            && (!shared || EquipmentRuntime::sameValues(beforeContainer, runtime->installedValues(2))),
                            "Connected allocation failure changed one actor, file, registry or publication");
                        ++failures;
                    }
                    else
                        require(trace.allocations(Phase::Installation) == 0 && trace.allocations(Phase::Publication) == 0
                            && trace.allocations(Phase::Retirement) == 0, "Connected success allocated after durability");
                }
            }
            std::cout << (shared ? "shared drop/take/restart allocation failures=" : "connected transfer/pair restart allocation failures=") << failures
                      << "; atomic actors/file/output; zero retained allocations or allocations after acceptance\n";
        }

        static void checkRuntime(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            size_t commits = 0, restarts = 0;
            for (int variant = 0; variant < 3; ++variant)
            {
                // This object contributes content only. Neither its inventories
                // nor its command helpers participate in runtime construction.
                PlainEquipmentFixture content;
                if (variant) content.enableLuck(false);
                if (variant == 2) content.enableScript();
                const auto shirt = ESM::RefId::stringRefId(variant == 2 ? "equipment_scripted_shirt" : "equipment_shirt");
                const std::array<EquipmentActorBinding, 2> actors{{
                    { ESM::RefId::stringRefId("equipment_actor"), shirt, variant == 2 ? 1 : 3, variant != 0 },
                    { ESM::RefId::stringRefId(variant ? "equipment_auto_npc" : "equipment_actor"),
                        shirt, variant == 2 ? -1 : -5, variant != 0 }
                }};
                MWScript::CompilerContext compiler(MWScript::CompilerContext::Type_Full);
                MWScript::ScriptManager declarations(content.mStore, compiler, 1);
                for (size_t actor = 0; actor < 2; ++actor)
                {
                    const auto path = scratch / (std::to_string(variant) + "-" + std::to_string(actor) + ".bin");
                    EquipmentBytes bytes;
                    PlainEquipmentValues saved;
                    std::unique_ptr<const EquipmentSuccess> success;
                    FileFaults faults;
                    {
                        WorldModel world(content.mStore, content.mReaders, 1);
                        LocalScripts scripts(content.mStore);
                        EquipmentRuntime runtime(content.mStore, world, scripts, "synthetic-equipment-runtime-1",
                            { 1, 2, 3 }, actors, content.mScriptLocals, &declarations);
                        const auto other = runtime.installedValues(1 - actor);
                        EquipmentFileSink file(path);
                        auto command = runtime.command(actor, true);
                        auto wrong = command;
                        wrong.mActor = runtime.command(1 - actor, true).mActor;
                        bool rejected = false;
                        try { runtime.execute({ command.mActor }, wrong, file, success, bytes, faults); }
                        catch (const std::invalid_argument&) { rejected = true; }
                        require(rejected && !success && bytes.empty() && !std::filesystem::exists(path),
                            "Runtime public command trusted caller mismatch was not atomic");
                        require(runtime.execute({ command.mActor }, command, file, success, bytes, faults)
                                == PersistenceResult::Accepted, "Runtime startup equip failed");
                        ++commits;
                        if (variant)
                            require(success->mLuck == std::optional{ std::array<float, 3>{ actor ? 72.f : 40.f, 9.f, 0.f } },
                                "Runtime construction lost NPC initialization or separate ability contribution");
                        if (variant == 2)
                        {
                            runtime.mItems[actor].getRefData().getLocals().mShorts[1] = 1;
                            const auto events = runtime.mActorEffects[actor].mListener.mCalls;
                            command = runtime.command(actor, true);
                            require(runtime.execute({ command.mActor }, command, file, success, bytes, faults)
                                    == PersistenceResult::Accepted && success->mSkipped
                                    && runtime.mActorEffects[actor].mListener.mCalls == events,
                                "Runtime skipped command emitted equipment change");
                            ++commits;
                        }
                        auto unchanged = runtime.installedValues(1 - actor);
                        unchanged.mLastGenerated = other.mLastGenerated; // Registry counter is shared.
                        require(sameValues(other, unchanged), "Runtime changed unrelated actor");
                        saved = runtime.installedValues(actor);
                    }
                    WorldModel world(content.mStore, content.mReaders, 1);
                    LocalScripts scripts(content.mStore);
                    EquipmentRuntime fresh(content.mStore, world, scripts, "synthetic-equipment-runtime-1",
                        { 1, 2, 3 }, actors, content.mScriptLocals, &declarations, actor);
                    const auto ids = referenceIds(saved);
                    std::unique_ptr<const PlainEquipmentValues> restored;
                    EquipmentBytes accepted;
                    require(fresh.restart(actor, path, ids, restored, accepted, faults) == FileReadResult::Read
                            && accepted == bytes && sameValues(*restored, saved)
                            && sameValues(fresh.installedValues(actor), saved)
                            && fresh.mActorEffects[actor].mListener.mCalls == 0,
                        "Runtime public fresh restart lost saved state or replayed effects");
                    ++restarts;
                    EquipmentFileSink file(path);
                    const auto command = fresh.command(actor, false);
                    require(fresh.execute({ command.mActor }, command, file, success, bytes, faults)
                            == PersistenceResult::Accepted && success->mShirt == InventoryInstanceId{},
                        "Runtime public recovered continuation failed");
                    ++commits;
                }
            }
            std::cout << "synthetic standalone runtime: plain/constant/scripted commits=" << commits
                      << " destroyed-owner recoveries=" << restarts << '\n';
        }

        static void checkRestartStaging()
        {
            for (size_t actor = 0; actor < 2; ++actor)
            {
                PlainEquipmentFixture source;
                source.seedValues(actor);
                PlainEquipmentValues saved;
                source.prepare(actor, true).exportValues(source.preparationContext(actor), saved);
                PlainEquipmentFixture fresh(actor);
                const auto ids = referenceIds(saved);
                const auto e = envelope(saved.mActor);
                const EquipmentBindings bindings{ e, fresh.mStore, ids };
                const auto witnesses = fresh.restartBindings(saved.mLastGenerated);
                auto input = std::make_unique<const RestoredPlainEquipment>(
                    RestoredPlainEquipment::restore(saved, fresh.mStore, saved.mActor));
                const auto before = fresh.snapshot();
                auto staged = fresh.stageRestart(actor, fresh.mActors[actor]->getPtr(), bindings, witnesses, input);
                require(!input && sameValues(*staged->mValues, saved), "restart staging lost owned values");
                for (const auto& object : saved.mObjects)
                {
                    const auto node = staged->mRegistry.at(object.mRef.mRefNum);
                    require(node.hasLiveReference() && !node.mRef->mWorldModel
                            && node.mContainerStore == &fresh.mInventories[actor]
                            && node.getCellRef().getCount(false) == object.mRef.mCount,
                        "restart staging lost exact detached identities/counts");
                }
                fresh.unchanged(before);
            }
            std::cout << "equipment fresh two-actor restart staging=2\n";
        }

        static void checkRestartSuccess(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            size_t cases = 0;
            std::unique_ptr<const PlainEquipmentValues> output;
            EquipmentBytes bytes;
            for (size_t actor = 0; actor < 2; ++actor)
                for (int variant = 0; variant < 7; ++variant)
                {
                    PlainEquipmentValues saved;
                    {
                        PlainEquipmentFixture source;
                        source.seedValues(actor);
                        if (variant == 1)
                        {
                            source.mInventories[actor].equip(InventoryStore::Slot_Shirt,
                                source.mInventories[actor].begin(), source.context(actor, actor));
                            source.mInventories[actor].mSelectedEnchantItem = source.mInventories[actor].begin();
                        }
                        source.prepare(actor, variant != 1).exportValues(source.preparationContext(actor), saved);
                    } // No source actors, store, services or nodes survive.
                    if (variant == 2)
                    {
                        saved.mObjects.clear();
                        saved.mSlots[InventoryStore::Slot_Shirt] = saved.mSelected = {};
                    }
                    if (variant == 3)
                    {
                        saved.mObjects.resize(1);
                        saved.mObjects.front().mRef.mCount = 0;
                        saved.mSlots[InventoryStore::Slot_Shirt] = {};
                        saved.mSelected = saved.mObjects.front().mRef.mRefNum;
                    }
                    if (variant == 4)
                    {
                        while (saved.mObjects.size() < PlainEquipmentValues::MaxItems)
                        {
                            auto object = saved.mObjects.front();
                            object.mRef.mRefNum = { static_cast<uint32_t>(20 + saved.mObjects.size()), -1 };
                            object.mRef.mCount = 0;
                            saved.mObjects.push_back(std::move(object));
                        }
                        saved.mLastGenerated = { 1000, -1 }; // Beyond all surviving IDs.
                        saved.mSelected = saved.mObjects.back().mRef.mRefNum;
                    }
                    if (variant == 5)
                        saved.mLastGenerated = { std::numeric_limits<uint32_t>::max(),
                            std::numeric_limits<int32_t>::min() };
                    if (variant == 6)
                        saved.mLastGenerated = { 0, -2 }; // Exact stock rollover, not a surviving-node maximum.
                    PlainEquipmentFixture fresh(actor);
                    fresh.seedValues(1 - actor);
                    if (variant == 5)
                        fresh.mWorld.mPtrRegistry.mRevision = std::numeric_limits<size_t>::max();
                    const auto ids = referenceIds(saved);
                    const auto e = envelope(saved.mActor);
                    const EquipmentBindings bindings{ e, fresh.mStore, ids };
                    const auto witnesses = fresh.restartBindings(saved.mLastGenerated);
                    const auto before = fresh.snapshot();
                    EquipmentFileSink file(scratch / "restart.bin");
                    FileFaults faults;
                    EquipmentBytes persisted;
                    require(file.write(saved, bindings, persisted, faults) == TestPersistenceResult::Accepted,
                        "equipment restart success file setup failed");
                    Allocations::Trace trace;
                    FileReadResult outcome;
                    {
                        Allocations::Observe observe(trace);
                        outcome = fresh.restartEquipment(actor, fresh.mActors[actor]->getPtr(), scratch / "restart.bin",
                            bindings, witnesses, output, bytes, faults);
                    }
                    require(outcome == FileReadResult::Read && output && sameValues(*output, saved)
                            && sameValues(fresh.installedValues(actor), saved) && bytes == persisted
                            && fresh.mWorld.getLastGeneratedRefNum() == saved.mLastGenerated
                            && fresh.mWorld.getPtrRegistryRevision() == before.mRegistry.mRevision + 1
                            && trace.allocations(Allocations::Phase::Installation) == 0
                            && trace.allocations(Allocations::Phase::Publication) == 0
                            && trace.allocations(Allocations::Phase::Retirement) == 0,
                        "equipment restart lost exact values/counters or allocated during installation/publication");
                    for (const auto& node : fresh.mInventories[actor].mLists.mClothes.mList)
                    {
                        const auto ptr = fresh.mWorld.getPtr(node.mRef.getRefNum());
                        require(ptr.hasLiveReference() && ptr.mRef == &node && node.mWorldModel == &fresh.mWorld
                                && ptr.mContainerStore == &fresh.mInventories[actor],
                            "equipment restart lost active/dormant registry binding");
                    }
                    require(fresh.mActorEffects[actor].mListener.mCalls == 0
                            && fresh.mActorEffects[actor].mListener.mRemovals.empty()
                            && fresh.mActorEffects[actor].mNotifications.empty()
                            && fresh.mActorEffects[actor].mInventoryUpdates == 0
                            && fresh.mScripts.snapshot() == before.mScripts && fresh.mEvents == before.mEvents,
                        "equipment restart replayed operation effects");
                    fresh.unchangedActor(before, 1 - actor);
                    for (const auto& [id, binding] : before.mRegistry.mEntries)
                        require(fresh.mWorld.snapshotPtrRegistry().mEntries.at(id) == binding,
                            "equipment restart changed retained registry mapping");
                    const auto installed = fresh.snapshot();
                    const auto* outputStorage = output.get();
                    const auto* byteStorage = bytes.data();
                    faults = {};
                    bool blocked = false;
                    try
                    {
                        fresh.restartEquipment(actor, fresh.mActors[actor]->getPtr(), scratch / "restart.bin",
                            bindings, witnesses, output, bytes, faults);
                    }
                    catch (const std::invalid_argument&)
                    {
                        blocked = true;
                    }
                    require(blocked && faults.mReads == 0 && output.get() == outputStorage
                            && sameValues(*output, saved) && bytes.data() == byteStorage && bytes == persisted,
                        "equipment restart reused consumed fresh authorization");
                    fresh.unchanged(installed);
                    ++cases;
                }
            require(output && !bytes.empty(), "equipment restart publication borrowed fixture storage");
            std::cout << "equipment fresh two-actor restart successes=" << cases << '\n';
        }

        static void checkRestartGuards()
        {
            size_t rejected = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (int test = 0; test < 38; ++test)
                {
                    PlainEquipmentFixture source;
                    source.seedValues(actor);
                    PlainEquipmentValues saved;
                    source.prepare(actor, true).exportValues(source.preparationContext(actor), saved);
                    PlainEquipmentFixture fresh(actor);
                    const auto ids = referenceIds(saved);
                    auto e = envelope(saved.mActor);
                    const ESMStore* content = &fresh.mStore;
                    auto caller = fresh.mActors[actor]->getPtr();
                    auto witnesses = fresh.restartBindings(saved.mLastGenerated);
                    auto input = std::make_unique<const RestoredPlainEquipment>(
                        RestoredPlainEquipment::restore(saved, fresh.mStore, saved.mActor));
                    EquipmentBytes accepted;
                    encodeEquipment(saved, { e, fresh.mStore, ids }, accepted);
                    auto staged = fresh.stageRestart(actor, caller, { e, fresh.mStore, ids }, witnesses, input);
                    // Reject after staging as well as before it: none of these
                    // witnesses authorize following a retired owner/store/node.
                    switch (test)
                    {
                        case 0: caller = fresh.mActors[1 - actor]->getPtr(); break;
                        case 1: caller.mContainerStore = &fresh.mInventories[actor]; break;
                        case 2: e.mRuntime += "-foreign"; break;
                        case 3: ++e.mContent[0]; break;
                        case 4: e.mActor = fresh.mActors[1 - actor]->getPtr().getCellRef().getRefNum(); break;
                        case 5: content = &source.mStore; break;
                        case 6: fresh.mFailedClosed = true; break;
                        case 7: fresh.mRestartActor.reset(); break;
                        case 8: fresh.mRestartActor = 1 - actor; break;
                        case 9: staged->mFresh.mOwner = &source; break;
                        case 10: staged->mFresh.mStores[actor] = &source.mInventories[actor]; break;
                        case 11: staged->mFresh.mLifetimes[actor].reset(); break;
                        case 12: staged->mFresh.mStorage[actor].reset(); break;
                        case 13: staged->mFresh.mScripts.reset(); break;
                        case 14: ++fresh.mWorld.mPtrRegistry.mRevision; break;
                        case 15: ++fresh.mWorld.mPtrRegistry.mLastGenerated.mIndex; break;
                        case 16: ++staged->mFresh.mSavedCounter.mIndex; break;
                        case 17: fresh.mInventories[actor].setInvListener(nullptr); break;
                        case 18: fresh.mInventories[actor].setContListener(&fresh.mListener); break;
                        case 19: fresh.mInventories[actor].mUpdatesEnabled = false; break;
                        case 20: fresh.mInventories[actor].mResolved = false; break;
                        case 21:
                            fresh.mInventories[actor].mSlots[InventoryStore::Slot_Shirt]
                                = fresh.mInventories[1 - actor].begin();
                            break;
                        case 22:
                            fresh.mInventories[actor].mSelectedEnchantItem = fresh.mInventories[1 - actor].begin();
                            break;
                        case 23: fresh.mActors[actor].reset(); break;
                        case 24:
                            fresh.mInventories[actor].~InventoryStore();
                            new (&fresh.mInventories[actor]) InventoryStore;
                            break;
                        case 25:
                            fresh.mScripts.~LocalScripts();
                            new (&fresh.mScripts) LocalScripts(fresh.mStore);
                            break;
                        case 26:
                        {
                            auto& nodes = fresh.mInventories[1 - actor].mLists.mClothes.mList;
                            nodes.front().mWorldModel = nullptr; // Leave a stale registry Ptr deliberately.
                            nodes.clear();
                            break;
                        }
                        case 27: staged->mSlots[InventoryStore::Slot_Shirt] = fresh.mInventories[1 - actor].begin(); break;
                        case 28: staged->mSelected = fresh.mInventories[1 - actor].begin(); break;
                        case 29: staged->mRegistry.begin()->second = source.mItems[actor]; break;
                        case 30: accepted.back() ^= 1; break;
                        case 31: staged->mRestored.reset(); break;
                        case 32:
                            const_cast<ESM::Clothing*>(fresh.mStore.get<ESM::Clothing>().search(
                                saved.mObjects.front().mRef.mRefID))->mScript = ESM::RefId::stringRefId("unsupported");
                            break;
                        case 33:
                            const_cast<ESM::Clothing*>(fresh.mStore.get<ESM::Clothing>().search(
                                saved.mObjects.front().mRef.mRefID))->mEnchant = ESM::RefId::stringRefId("unsupported");
                            break;
                        case 34:
                            fresh.mInventories[actor].mSlots[InventoryStore::Slot_Helmet]
                                = fresh.mInventories[1 - actor].begin();
                            break;
                        case 35:
                            fresh.mInventories[actor].setPtr(fresh.mActors[1 - actor]->getPtr(), fresh.mWorld);
                            break;
                        case 36:
                            while (fresh.mWorld.mPtrRegistry.mIndex.size() <= 132)
                                fresh.mWorld.mPtrRegistry.mIndex.emplace(
                                    ESM::RefNum{ static_cast<uint32_t>(100 + fresh.mWorld.mPtrRegistry.mIndex.size()), -1 },
                                    fresh.mItems[1 - actor]);
                            break;
                        case 37:
                            staged->mRestored->installationCandidate(fresh.mStore, saved.mActor,
                                saved.mLastGenerated).mLists.mClothes.mList.front().mBase
                                = source.mStore.get<ESM::Clothing>().search(saved.mObjects.front().mRef.mRefID);
                            break;
                    }
                    const auto before = fresh.snapshot();
                    const auto* stagedStorage = staged.get();
                    const auto acceptedValue = accepted;
                    const auto* acceptedStorage = accepted.data();
                    auto output = std::make_unique<const PlainEquipmentValues>(saved);
                    const auto* outputStorage = output.get();
                    EquipmentBytes bytes{ 'o', 'l', 'd' };
                    const auto* bytesStorage = bytes.data();
                    bool caught = false;
                    try
                    {
                        fresh.installRestart(actor, caller, { e, *content, ids }, staged, accepted, output, bytes);
                    }
                    catch (const std::invalid_argument&)
                    {
                        caught = true;
                    }
                    require(caught && staged.get() == stagedStorage && accepted == acceptedValue
                            && accepted.data() == acceptedStorage && output.get() == outputStorage
                            && sameValues(*output, saved) && bytes == EquipmentBytes{ 'o', 'l', 'd' }
                            && bytes.data() == bytesStorage,
                        "equipment restart stale installation changed prior state/output");
                    fresh.unchanged(before);
                    ++rejected;
                }

            for (size_t actor = 0; actor < 2; ++actor)
                for (int test = 0; test < 9; ++test)
                {
                    PlainEquipmentFixture source;
                    PlainEquipmentValues saved;
                    source.prepare(actor, true).exportValues(source.preparationContext(actor), saved);
                    PlainEquipmentFixture fresh(actor);
                    auto e = envelope(saved.mActor);
                    const auto ids = referenceIds(saved);
                    auto witnesses = fresh.restartBindings(saved.mLastGenerated);
                    const ESMStore* restoredContent = &fresh.mStore;
                    if (test == 0)
                    {
                        saved.mObjects.front().mRef.mRefNum = fresh.mItems[1 - actor].getCellRef().getRefNum();
                        saved.mSlots[InventoryStore::Slot_Shirt] = saved.mObjects.front().mRef.mRefNum;
                    }
                    if (test == 1)
                        ++witnesses.mSavedCounter.mIndex;
                    if (test == 2)
                        restoredContent = &source.mStore;
                    if (test == 3)
                        saved.mActor = fresh.mActors[1 - actor]->getPtr().getCellRef().getRefNum();
                    auto input = std::make_unique<const RestoredPlainEquipment>(
                        RestoredPlainEquipment::restore(saved, *restoredContent, saved.mActor));
                    if (test == 4)
                        input.reset();
                    if (test == 5)
                        fresh.mRestartActor.reset();
                    if (test == 6)
                    {
                        PlainEquipmentFixture expired(actor);
                        witnesses = expired.restartBindings(saved.mLastGenerated);
                    }
                    if (test == 7)
                    {
                        saved.mObjects.clear();
                        saved.mSlots[InventoryStore::Slot_Shirt] = saved.mSelected = {};
                        auto other = fresh.mItems[1 - actor];
                        fresh.mWorld.mPtrRegistry.mIndex.erase(other.getCellRef().getRefNum());
                        other.getCellRef().setRefNum({ 100, -1 });
                        fresh.mWorld.registerPtr(other);
                        // Covers this actor, but not the unrelated retained item.
                        saved.mLastGenerated = saved.mActor;
                        witnesses = fresh.restartBindings(saved.mLastGenerated);
                        input = std::make_unique<const RestoredPlainEquipment>(
                            RestoredPlainEquipment::restore(saved, fresh.mStore, saved.mActor));
                    }
                    if (test == 8)
                    {
                        ManualRef item(fresh.mStore, ESM::RefId::stringRefId("equipment_shirt"));
                        fresh.mInventories[actor].addNewStack(item.getPtr(), 1);
                    }
                    const auto before = fresh.snapshot();
                    const auto* inputStorage = input.get();
                    bool caught = false;
                    try
                    {
                        fresh.stageRestart(actor, fresh.mActors[actor]->getPtr(), { e, fresh.mStore, ids }, witnesses, input);
                    }
                    catch (const std::invalid_argument&)
                    {
                        caught = true;
                    }
                    require(caught && input.get() == inputStorage, "equipment restart staging accepted invalid input");
                    if (input)
                    {
                        PlainEquipmentValues retained;
                        input->exportValues(retained);
                        require(sameValues(retained, saved), "restart rejection changed detached input values");
                    }
                    fresh.unchanged(before);
                    ++rejected;
                }
            std::cout << "equipment restart stale/binding/lifetime rejections=" << rejected << '\n';
        }

        static void checkRestartReadFailures(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            size_t rejected = 0;
            for (size_t actor = 0; actor < 2; ++actor)
            {
                PlainEquipmentFixture source;
                source.seedValues(actor);
                PlainEquipmentValues saved;
                source.prepare(actor, true).exportValues(source.preparationContext(actor), saved);
                PlainEquipmentFixture fresh(actor);
                const auto ids = referenceIds(saved);
                const auto e = envelope(saved.mActor);
                const EquipmentBindings bindings{ e, fresh.mStore, ids };
                const auto witnesses = fresh.restartBindings(saved.mLastGenerated);
                EquipmentBytes persisted;
                encodeEquipment(saved, bindings, persisted);
                const auto path = scratch / "read.bin";
                auto output = std::make_unique<const PlainEquipmentValues>(fresh.installedValues(actor));
                const auto* outputStorage = output.get();
                const auto outputValue = *output;
                EquipmentBytes bytes{ 'o', 'l', 'd' };
                const auto* bytesStorage = bytes.data();
                const auto before = fresh.snapshot();
                for (int test = 0; test < 12; ++test)
                {
                    auto input = persisted;
                    FileFaults faults;
                    const std::array failures{ FileFault::ReadOpen, FileFault::ReadSize, FileFault::Read,
                        FileFault::ReadEof, FileFault::ReadClose };
                    if (test < 5)
                        faults = { failures[test], 17 };
                    if (test == 5)
                        input.resize(input.size() - 1);
                    if (test == 6)
                        input.front() ^= 1;
                    if (test == 7)
                        input.push_back('x');
                    if (test == 8)
                        input.clear();
                    if (test == 9)
                    {
                        auto bad = saved;
                        bad.mActor = fresh.mActors[1 - actor]->getPtr().getCellRef().getRefNum();
                        const auto foreign = envelope(bad.mActor);
                        encodeEquipment(bad, { foreign, fresh.mStore, ids }, input);
                    }
                    if (test == 10)
                    {
                        auto bad = e;
                        bad.mRuntime += "-foreign";
                        encodeEquipment(saved, { bad, fresh.mStore, ids }, input);
                    }
                    if (test == 11)
                    {
                        auto bad = e;
                        ++bad.mContent[0];
                        encodeEquipment(saved, { bad, fresh.mStore, ids }, input);
                    }
                    writeEquipmentInput(path, input);
                    bool caught = false;
                    try
                    {
                        caught = fresh.restartEquipment(actor, fresh.mActors[actor]->getPtr(), path,
                            bindings, witnesses, output, bytes, faults) != FileReadResult::Read;
                    }
                    catch (const std::invalid_argument&)
                    {
                        caught = true;
                    }
                    require(caught && output.get() == outputStorage && sameValues(*output, outputValue)
                            && bytes.data() == bytesStorage && bytes == EquipmentBytes{ 'o', 'l', 'd' }
                            && equipmentFileBytes(path) == input && fresh.mRestartActor == actor,
                        "equipment restart read/decode failure changed prior state/output");
                    fresh.unchanged(before);
                    ++rejected;
                }
                writeEquipmentInput(path, persisted);
                FileFaults faults;
                require(fresh.restartEquipment(actor, fresh.mActors[actor]->getPtr(), path, bindings, witnesses,
                            output, bytes, faults) == FileReadResult::Read && sameValues(*output, saved),
                    "equipment restart read/decode failure prevented safe retry");
            }
            std::cout << "equipment restart read/decode rejections=" << rejected << '\n';
        }

        static void checkRestartAllocations(const std::filesystem::path& scratch)
        {
            using namespace Allocations;
            EquipmentScratch directory(scratch);
            size_t failures = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                {
                    PlainEquipmentFixture source;
                    source.seedValues(actor);
                    if (!equip)
                        source.mInventories[actor].equip(InventoryStore::Slot_Shirt,
                            source.mInventories[actor].begin(), source.context(actor, actor));
                    PlainEquipmentValues saved;
                    source.prepare(actor, equip).exportValues(source.preparationContext(actor), saved);
                    const auto ids = referenceIds(saved);
                    const auto e = envelope(saved.mActor);
                    const auto path = scratch / "allocations.bin";
                    EquipmentBytes persisted;
                    encodeEquipment(saved, { e, source.mStore, ids }, persisted);
                    writeEquipmentInput(path, persisted);
                    size_t allocations = 0;
                    // A successful run measures every fallible step. Each failure
                    // then gets its own explicit fresh fixture and prior outputs.
                    for (size_t fail = 0; fail <= allocations + 1; ++fail)
                    {
                        auto fresh = std::make_unique<PlainEquipmentFixture>(actor);
                        const EquipmentBindings bindings{ e, fresh->mStore, ids };
                        const auto witnesses = fresh->restartBindings(saved.mLastGenerated);
                        const auto before = fresh->snapshot();
                        auto output = std::make_unique<const PlainEquipmentValues>(fresh->installedValues(actor));
                        const auto* outputStorage = output.get();
                        const auto outputValue = *output;
                        EquipmentBytes bytes{ 'o', 'l', 'd' };
                        const auto* bytesStorage = bytes.data();
                        FileFaults faults;
                        Trace trace;
                        bool caught = false;
                        FileReadResult outcome = FileReadResult::Unavailable;
                        {
                            Observe observe(trace, fail);
                            try
                            {
                                outcome = fresh->restartEquipment(actor, fresh->mActors[actor]->getPtr(), path,
                                    bindings, witnesses, output, bytes, faults);
                            }
                            catch (const std::exception&)
                            {
                                caught = true;
                            }
                            if (!caught)
                            {
                                // Include cleanup of installed storage/publication
                                // in tracking; successful ownership is not a leak.
                                output.reset();
                                EquipmentBytes{}.swap(bytes);
                                fresh.reset();
                            }
                        }
                        if (fail == 0)
                            allocations = trace.mTotal;
                        require(trace.mOutstanding == 0 && trace.mTrackingOverflow == 0,
                            "equipment restart allocation failure or cleanup leaked");
                        if (fail > 0 && fail <= allocations)
                        {
                            require(caught && trace.mFailures == 1 && output.get() == outputStorage
                                    && sameValues(*output, outputValue) && bytes.data() == bytesStorage
                                    && bytes == EquipmentBytes{ 'o', 'l', 'd' } && fresh->mRestartActor == actor
                                    && trace.visits(Phase::Installation) == 0 && trace.visits(Phase::Publication) == 0,
                                "equipment restart allocation rejection changed prior state/output");
                            fresh->unchanged(before);
                            ++failures;
                        }
                        else
                            require(!caught && outcome == FileReadResult::Read && trace.mTotal == allocations
                                    && trace.mFailures == 0 && trace.allocations(Phase::Installation) == 0
                                    && trace.allocations(Phase::Publication) == 0 && trace.allocations(Phase::Retirement) == 0,
                                "equipment restart failed after final allocation or allocated during installation");
                        require(equipmentFileBytes(path) == persisted, "equipment restart allocation changed file");
                    }
                    require(allocations > 0, "equipment restart allocation coverage missing");
                }
            std::cout << "equipment restart individually-failed allocations=" << failures << '\n';
        }

        static void checkInstallationPreparation()
        {
            size_t cases = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                {
                    PlainEquipmentFixture f;
                    if (!equip)
                        f.mInventories[actor].equip(InventoryStore::Slot_Shirt,
                            f.mInventories[actor].begin(), f.context(actor, actor));
                    f.bindEffects(actor);
                    const auto before = f.snapshot();
                    const auto expected = f.prepare(actor, equip).result();
                    const auto caller = f.mActors[actor]->getPtr();
                    auto staged = f.stageInstallation(actor, caller, f.prepare(actor, equip));
                    require(*staged->mResult == expected && staged->mEffects.mListener.mCalls == (equip ? 2 : 1)
                            && staged->mEffects.mInventoryUpdates == (equip ? 2 : 0)
                            && f.mActorEffects[actor].mListener.mCalls == 0
                            && f.mActorEffects[actor].mInventoryUpdates == 0,
                        "equipment installation preparation lost effects or mutated live consumers");
                    require(staged->mRevision == before.mRegistry.mRevision + (equip ? 1 : 0)
                            && staged->mSaved.mLastGenerated == expected.mLastGenerated,
                        "equipment installation preparation inferred counters");
                    for (const auto& item : expected.mItems)
                    {
                        const auto node = staged->mRegistry.at(item.mIdentity);
                        require(node.getCellRef().getCount(false) == item.mCount
                                && node.mContainerStore == &f.mInventories[actor] && !node.mRef->mWorldModel,
                            "equipment staged registry lost membership or attached live service");
                    }
                    f.unchanged(before);
                    ++cases;
                }
            std::cout << "equipment actor-local installation/effect preparations=" << cases << '\n';
        }

        // Test target only, serialized synchronous access; no arbitrary sink or
        // callback may reenter between final validation and file acceptance.
        // Uncertainty poisons this whole fixture, even with another file adapter.
        static void checkDurableSuccess(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            size_t cases = 0;
            std::unique_ptr<const PlainEquipmentResult> output;
            EquipmentBytes bytes;
            for (int variant = 0; variant < 9; ++variant)
            {
                PlainEquipmentFixture f;
                for (size_t actor = 0; actor < 2; ++actor)
                {
                    auto& inventory = f.mInventories[actor];
                    f.seedValues(actor);
                    const bool equip = variant < 3 || variant >= 6;
                    if (variant == 0 || variant == 3 || variant == 7)
                        f.mItems[actor].getCellRef().setCount(actor == 0 ? 1 : -1);
                    if (!equip || variant == 8)
                        inventory.equip(InventoryStore::Slot_Shirt, inventory.begin(), f.context(actor, actor));
                    if (variant == 5)
                        std::next(inventory.begin())->getCellRef().setSoul(ESM::RefId::stringRefId("different_soul"));
                    if (variant == 8)
                    {
                        auto shirt = *f.mItems[actor].get<ESM::Clothing>()->mBase;
                        shirt.mId = ESM::RefId::stringRefId(
                            actor == 0 ? "durable_replacement_shirt_a" : "durable_replacement_shirt_b");
                        f.mStore.insertStatic(shirt);
                        ManualRef replacement(f.mStore, shirt.mId);
                        auto item = inventory.addNewStack(replacement.getPtr(), actor == 0 ? 2 : -2);
                        f.mWorld.registerPtr(*item);
                        f.mItems[actor] = *item;
                    }
                    if (variant == 2 || variant == 6)
                    {
                        const size_t nodes = variant == 6 ? PreparedPlainEquipment::MaxItems - 1 : 1;
                        for (size_t i = 0; i < nodes; ++i)
                        {
                            auto dormant = inventory.addNewStack(f.mItems[actor], 1);
                            dormant->getCellRef().unsetRefNum();
                            f.mWorld.registerPtr(*dormant);
                            dormant->getCellRef() = dormant->getCellRef().copyWithCount(0);
                            inventory.mSelectedEnchantItem = dormant;
                        }
                    }
                    else
                        inventory.setSelectedEnchantItem(inventory.begin());
                    // Keep every previously installed actor identity covered.
                    if (variant == 6)
                        f.mWorld.setLastGeneratedRefNum({ std::numeric_limits<uint32_t>::max(), -10 - int(actor) });
                    else if (variant == 7)
                        f.mWorld.setLastGeneratedRefNum(
                            { std::numeric_limits<uint32_t>::max(), std::numeric_limits<int32_t>::min() });
                    else
                        f.mWorld.setLastGeneratedRefNum({ 900, -10 - int(actor) });
                    f.mWorld.mPtrRegistry.mRevision = std::numeric_limits<size_t>::max();
                    f.bindEffects(actor);
                    const auto before = f.snapshot();
                    const auto oldItem = f.mItems[actor];
                    auto prepared = f.prepare(actor, equip);
                    const auto expected = prepared.result();
                    PlainEquipmentValues saved;
                    prepared.exportValues(f.preparationContext(actor), saved);
                    const auto ids = referenceIds(saved);
                    const auto e = envelope(saved.mActor);
                    const EquipmentBindings bindings{ e, f.mStore, ids };
                    const auto path = scratch / (actor == 0 ? "actor-a.bin" : "actor-b.bin");
                    EquipmentFileSink file(path);
                    FileFaults faults{ FileFault::None, 17 };
                    Allocations::Trace trace;
                    TestPersistenceResult outcome;
                    {
                        Allocations::Observe observe(trace);
                        outcome = f.commitEquipment(actor, f.mActors[actor]->getPtr(), std::move(prepared),
                            file, bindings, output, bytes, faults);
                    }
                    require(outcome == TestPersistenceResult::Accepted && output && *output == expected
                            && bytes == equipmentFileBytes(path) && !oldItem.hasLiveReference()
                            && trace.allocations(Allocations::Phase::Installation) == 0
                            && trace.allocations(Allocations::Phase::Publication) == 0
                            && trace.allocations(Allocations::Phase::Retirement) == 0,
                        "equipment durable success lost publication or allocated after acceptance");
                    PlainEquipmentValues decoded;
                    decodeEquipment(bytes, bindings, decoded);
                    require(sameValues(saved, decoded) && sameValues(saved, f.installedValues(actor)),
                        "equipment durable install differs from complete persisted values");
                    size_t splits = 0, updates = 0;
                    int calls = 0;
                    std::vector<std::pair<ESM::RefNum, int>> removals;
                    for (const auto& effect : expected.mEffects)
                    {
                        using Kind = PlainEquipmentResult::EffectKind;
                        splits += effect.mKind == Kind::RegisterSplit;
                        updates += effect.mKind == Kind::InventoryUpdated;
                        calls += effect.mKind == Kind::EquipmentChanged || effect.mKind == Kind::ItemRemoved;
                        if (effect.mKind == Kind::ItemRemoved)
                            removals.emplace_back(effect.mItem, effect.mCount);
                    }
                    require(f.mWorld.getPtrRegistryRevision() == before.mRegistry.mRevision + splits
                            && f.mWorld.getLastGeneratedRefNum() == expected.mLastGenerated
                            && f.mActorEffects[actor].mListener.mCalls == calls
                            && f.mActorEffects[actor].mInventoryUpdates == updates
                            && f.mActorEffects[actor].mListener.mRemovals == removals
                            && f.mActorEffects[actor].mNotifications == std::vector<ESM::RefNum>(updates, expected.mActor)
                            && f.mScripts.snapshot() == before.mScripts && f.mEvents == before.mEvents,
                        "equipment durable install lost exact counters or stock effects");
                    for (const auto& node : inventory.mLists.mClothes.mList)
                    {
                        const auto registered = f.mWorld.getPtr(node.mRef.getRefNum());
                        require(registered.hasLiveReference() && registered.mRef == &node
                                && registered.mContainerStore == &inventory && node.mWorldModel == &f.mWorld,
                            "equipment durable registry lost active/dormant membership");
                    }
                    f.unchangedActor(before, 1 - actor);
                    const auto registry = f.mWorld.snapshotPtrRegistry();
                    for (const auto& [id, binding] : before.mRegistry.mEntries)
                        if (binding.getContainer() != &inventory)
                            require(registry.mEntries.at(id) == binding, "equipment install changed unrelated mapping");
                    ++cases;
                }
            }
            require(output && !output->mItems.empty() && !bytes.empty(),
                "equipment owned publication did not survive fixture destruction");
            std::cout << "equipment durable two-actor successes=" << cases << '\n';
        }

        static void checkCommitGuards(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            size_t rejected = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (int test = 0; test < 31; ++test)
                {
                    PlainEquipmentFixture f;
                    f.bindEffects(actor);
                    f.seedValues(actor);
                    auto& inventory = f.mInventories[actor];
                    if (test == 17)
                        inventory.setInvListener(&f.mListener);
                    if (test == 18)
                        inventory.setContListener(&f.mListener);
                    if (test == 19)
                        inventory.setInvListener(nullptr);
                    auto caller = f.mActors[actor]->getPtr();
                    auto prepared = f.prepare(actor, true);
                    auto prior = f.installedValues(actor);
                    const auto ids = referenceIds(prior);
                    auto e = envelope(prior.mActor);
                    ESMStore foreignContent;
                    const ESMStore* content = &f.mStore;
                    const auto path = scratch / "guard.bin";
                    EquipmentFileSink file(path);
                    FileFaults faults;
                    EquipmentBytes priorBytes;
                    require(file.write(prior, { e, f.mStore, ids }, priorBytes, faults)
                            == TestPersistenceResult::Accepted,
                        "equipment commit guard prior file setup failed");
                    std::unique_ptr<const PlainEquipmentResult> output
                        = std::make_unique<const PlainEquipmentResult>(prepared.result());
                    const auto* outputStorage = output.get();
                    const auto outputValue = *output;
                    EquipmentBytes bytes{ 'o', 'l', 'd' };
                    const auto bytesValue = bytes;
                    const auto* bytesStorage = bytes.data();
                    std::optional<InventoryStore> alternate;
                    switch (test)
                    {
                        case 0:
                            caller = f.mActors[1 - actor]->getPtr();
                            break;
                        case 1:
                            caller.mContainerStore = &f.mInventories[1 - actor];
                            break;
                        case 2:
                            f.mActors[actor].reset();
                            break;
                        case 3:
                            f.mActors[actor] = std::make_unique<ManualRef>(f.mStore,
                                ESM::RefId::stringRefId("equipment_actor"));
                            f.mActors[actor]->getPtr().getCellRef().setRefNum(prior.mActor);
                            f.mWorld.registerPtr(f.mActors[actor]->getPtr());
                            break;
                        case 4:
                            f.mItems[actor].getCellRef().setCount(2);
                            break;
                        case 5:
                            inventory.setSelectedEnchantItem(inventory.begin());
                            break;
                        case 6:
                            inventory.mSlots[InventoryStore::Slot_Shirt] = inventory.begin();
                            break;
                        case 7:
                            f.mWorld.registerPtr(f.mItems[actor]);
                            break;
                        case 8:
                            f.mWorld.setLastGeneratedRefNum({ 99, -3 });
                            break;
                        case 9:
                            inventory = InventoryStore();
                            break;
                        case 10:
                        {
                            auto& node = inventory.mLists.mClothes.mList.front();
                            const auto base = node.mBase;
                            const auto ref = node.mRef;
                            std::destroy_at(&node);
                            std::construct_at(&node, ESM::makeBlankCellRef(), base);
                            node.mRef = ref;
                            Ptr replacement(&node, nullptr);
                            replacement.mContainerStore = &inventory;
                            f.mWorld.registerPtr(replacement);
                            break;
                        }
                        case 11:
                            std::destroy_at(&f.mScripts);
                            std::construct_at(&f.mScripts, f.mStore);
                            break;
                        case 12:
                            content = &foreignContent;
                            break;
                        case 13:
                            e.mRuntime += "_foreign";
                            break;
                        case 14:
                            e.mContent[0] ^= 1;
                            break;
                        case 15:
                            e.mActor = f.mActors[1 - actor]->getPtr().getCellRef().getRefNum();
                            break;
                        case 16:
                            inventory.setInvListener(&f.mListener);
                            break;
                        case 20:
                            inventory.mUpdatesEnabled = false;
                            break;
                        case 21:
                            inventory.mSlots[InventoryStore::Slot_Robe] = inventory.begin();
                            break;
                        case 22:
                            const_cast<ESM::Clothing*>(f.mItems[actor].get<ESM::Clothing>()->mBase)->mScript
                                = ESM::RefId::stringRefId("unsupported_equipment_script");
                            break;
                        case 23:
                            const_cast<ESM::Clothing*>(f.mItems[actor].get<ESM::Clothing>()->mBase)->mEnchant
                                = ESM::RefId::stringRefId("unsupported_equipment_enchantment");
                            break;
                        case 24:
                        case 25:
                        {
                            alternate.emplace();
                            alternate->setPtr(caller, f.mWorld);
                            Misc::Rng::Generator rng{ 0 };
                            alternate->fill({}, {}, rng);
                            auto item = *alternate->addNewStack(f.mItems[actor], 2);
                            item.getCellRef().unsetRefNum();
                            f.mWorld.registerPtr(item);
                            prepared = PreparedPlainEquipment::prepare(ContainerStoreResolution(*alternate, caller),
                                item, item.getCellRef().getRefNum(), f.mWorld.getPtrRegistryRevision(), true,
                                f.preparationContext(actor));
                            if (test == 25)
                            {
                                alternate.reset();
                                alternate.emplace(); // Same address, new store lifetime.
                            }
                            break;
                        }
                        case 26:
                            const_cast<PlainEquipmentResult&>(prepared.result()).mEffects.front().mKind
                                = static_cast<PlainEquipmentResult::EffectKind>(999);
                            break;
                        case 27:
                            f.mActorEffects[actor].mListener.mCalls = std::numeric_limits<int>::max();
                            break;
                        case 28:
                            f.mActorEffects[actor].mNotifications.assign(ActorEffects::MaxPending, prior.mActor);
                            break;
                        case 29:
                            f.mActorEffects[actor].mListener.mRemovals.assign(
                                ActorEffects::MaxPending, { prior.mObjects.front().mRef.mRefNum, 1 });
                            break;
                        case 30:
                            f.mActorEffects[actor].mNotifications.resize(ActorEffects::MaxPending + 1);
                            break;
                    }
                    const auto before = f.snapshot();
                    faults = {};
                    bool failed = false;
                    Allocations::Trace trace;
                    {
                        Allocations::Observe observe(trace);
                        try
                        {
                            f.commitEquipment(actor, caller, std::move(prepared), file,
                                { e, *content, ids }, output, bytes, faults);
                        }
                        catch (const std::invalid_argument& error)
                        {
                            failed = !std::string_view(error.what()).empty();
                        }
                    }
                    if (!failed)
                        std::cerr << "equipment commit guard actor=" << actor << " case=" << test << '\n';
                    require(failed && output.get() == outputStorage && *output == outputValue
                            && bytes == bytesValue && bytes.data() == bytesStorage && faults.mWrites == 0
                            && trace.visits(Allocations::Phase::Persistence) == 0
                            && trace.visits(Allocations::Phase::Installation) == 0
                            && trace.visits(Allocations::Phase::Publication) == 0
                            && !file.failedClosed() && !f.mFailedClosed && equipmentFileBytes(path) == priorBytes,
                        "equipment commit stale/binding/effect rejection changed prior state or output");
                    f.unchanged(before);
                    ++rejected;
                }
            std::cout << "equipment commit stale/binding/lifetime/effect rejections=" << rejected << '\n';
        }

        static void checkCommitPersistence(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            size_t safe = 0, uncertain = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                    for (auto failure : { FileFault::Create, FileFault::Write, FileFault::Flush, FileFault::Close,
                             FileFault::Replace, FileFault::ReplaceError, FileFault::AfterReplace, FileFault::Barrier,
                             FileFault::ReadOpen, FileFault::ReadSize, FileFault::Read, FileFault::ReadEof,
                             FileFault::ReadClose })
                    {
                        PlainEquipmentFixture f;
                        f.seedValues(actor);
                        if (!equip)
                            f.mInventories[actor].equip(InventoryStore::Slot_Shirt,
                                f.mInventories[actor].begin(), f.context(actor, actor));
                        f.bindEffects(actor);
                        f.bindEffects(1 - actor);
                        auto prepared = f.prepare(actor, equip);
                        PlainEquipmentValues saved;
                        prepared.exportValues(f.preparationContext(actor), saved);
                        const auto prior = f.installedValues(actor);
                        const auto ids = referenceIds(saved);
                        const auto e = envelope(saved.mActor);
                        const EquipmentBindings bindings{ e, f.mStore, ids };
                        const auto path = scratch / "persistence.bin";
                        EquipmentFileSink file(path);
                        FileFaults faults;
                        EquipmentBytes priorBytes, newBytes;
                        require(file.write(prior, bindings, priorBytes, faults) == TestPersistenceResult::Accepted,
                            "equipment commit persistence prior file setup failed");
                        encodeEquipment(saved, bindings, newBytes);
                        require(priorBytes != newBytes, "equipment commit persistence needs distinct complete files");
                        EquipmentBytes bytes{ 'o', 'l', 'd' };
                        const auto bytesValue = bytes;
                        const auto* bytesStorage = bytes.data();
                        auto output = std::make_unique<const PlainEquipmentResult>(prepared.result());
                        const auto* outputStorage = output.get();
                        const auto outputValue = *output;
                        const auto before = f.snapshot();
                        const auto caller = f.mActors[actor]->getPtr();
                        faults = { failure, 17 };
                        Allocations::Trace trace;
                        TestPersistenceResult outcome;
                        {
                            Allocations::Observe observe(trace);
                            outcome = f.commitEquipment(actor, caller, std::move(prepared), file,
                                bindings, output, bytes, faults);
                        }
                        const bool poisoned = failure >= FileFault::ReplaceError;
                        const auto actual = equipmentFileBytes(path);
                        const auto unchanged = [&] {
                            require(output.get() == outputStorage && *output == outputValue
                                    && bytes == bytesValue && bytes.data() == bytesStorage,
                                "equipment commit persistence changed prior publication");
                            f.unchanged(before);
                        };
                        require(outcome == (poisoned ? TestPersistenceResult::Uncertain : TestPersistenceResult::Rejected)
                                && file.failedClosed() == poisoned && f.mFailedClosed == poisoned
                                && trace.visits(Allocations::Phase::Installation) == 0
                                && trace.visits(Allocations::Phase::Publication) == 0
                                && trace.mOutstanding == 0 && trace.mTrackingOverflow == 0
                                && actual == (failure > FileFault::ReplaceError ? newBytes : priorBytes)
                                && !std::filesystem::exists(std::filesystem::path(path).concat(".tmp")),
                            "equipment commit persistence failure installed effects or left incomplete bytes");
                        unchanged();
                        if (poisoned)
                        {
                            // Both the used adapter and a fresh adapter are blocked;
                            // another actor cannot bypass fixture-wide uncertainty.
                            EquipmentFileSink fresh(path);
                            for (bool freshAdapter : { false, true })
                            {
                                auto other = f.prepare(1 - actor, true);
                                Allocations::Trace retry;
                                faults = {};
                                {
                                    Allocations::Observe observe(retry, 1);
                                    outcome = f.commitEquipment(1 - actor, f.mActors[1 - actor]->getPtr(),
                                        std::move(other), freshAdapter ? fresh : file, bindings, output, bytes, faults);
                                }
                                require(outcome == TestPersistenceResult::Uncertain && retry.mTotal == 0
                                        && faults.mWrites == 0 && equipmentFileBytes(path) == actual,
                                    "equipment uncertain fixture allowed a retry through another actor/sink");
                                unchanged();
                            }
                            std::unique_ptr<const RestoredPlainEquipment> restored;
                            require(restartEquipmentFile(path, bindings, restored, faults) == FileReadResult::Read,
                                "equipment uncertain file did not restore detached");
                            PlainEquipmentValues values;
                            restored->exportValues(values);
                            require(sameValues(values, failure == FileFault::ReplaceError ? prior : saved),
                                "equipment uncertain file did not contain complete prior/new values");
                            PlainEquipmentFixture recovered(actor);
                            const EquipmentBindings rebound{ e, recovered.mStore, ids };
                            const auto witnesses = recovered.restartBindings(values.mLastGenerated);
                            std::unique_ptr<const PlainEquipmentValues> recoveredOutput;
                            EquipmentBytes recoveredBytes;
                            const auto recoveredBefore = recovered.snapshot();
                            require(recovered.restartEquipment(actor, recovered.mActors[actor]->getPtr(), path,
                                        rebound, witnesses, recoveredOutput, recoveredBytes, faults) == FileReadResult::Read
                                    && sameValues(recovered.installedValues(actor), values)
                                    && sameValues(*recoveredOutput, values) && recoveredBytes == actual
                                    && recovered.mActorEffects[actor].mListener.mCalls == 0
                                    && recovered.mActorEffects[actor].mInventoryUpdates == 0,
                                "uncertain equipment commit did not install complete prior/new file in fresh fixture");
                            recovered.unchangedActor(recoveredBefore, 1 - actor);
                            bool blocked = false;
                            try
                            {
                                f.restartEquipment(actor, caller, path, bindings, witnesses, recoveredOutput,
                                    recoveredBytes, faults);
                            }
                            catch (const std::invalid_argument&)
                            {
                                blocked = true;
                            }
                            require(blocked && f.mFailedClosed, "equipment restart resumed uncertain old fixture");
                            unchanged();
                            ++uncertain;
                        }
                        else
                        {
                            faults = {};
                            require(f.commitEquipment(actor, caller, f.prepare(actor, equip), file,
                                        bindings, output, bytes, faults) == TestPersistenceResult::Accepted
                                    && sameValues(saved, f.installedValues(actor)),
                                "equipment safe persistence rejection prevented valid retry");
                            ++safe;
                        }
                    }
            std::cout << "equipment commit safe persistence failures=" << safe << " uncertain=" << uncertain << '\n';
        }

        static void checkCommitAllocations(const std::filesystem::path& scratch)
        {
            using namespace Allocations;
            EquipmentScratch directory(scratch);
            size_t failures = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                {
                    auto f = std::make_unique<PlainEquipmentFixture>();
                    f->seedValues(actor);
                    if (!equip)
                        f->mInventories[actor].equip(InventoryStore::Slot_Shirt,
                            f->mInventories[actor].begin(), f->context(actor, actor));
                    f->bindEffects(actor);
                    PlainEquipmentValues saved;
                    f->prepare(actor, equip).exportValues(f->preparationContext(actor), saved);
                    const auto ids = referenceIds(saved);
                    const auto e = envelope(saved.mActor);
                    const EquipmentBindings bindings{ e, f->mStore, ids };
                    const auto path = scratch / "allocations.bin";
                    EquipmentFileSink file(path);
                    EquipmentBytes priorBytes;
                    FileFaults faults;
                    require(file.write(f->installedValues(actor), bindings, priorBytes, faults)
                            == TestPersistenceResult::Accepted,
                        "equipment commit allocation prior file setup failed");
                    auto output = std::make_unique<const PlainEquipmentResult>(f->prepare(1 - actor, true).result());
                    const auto* outputStorage = output.get();
                    const auto outputValue = *output;
                    EquipmentBytes bytes{ 'o', 'l', 'd' };
                    const auto* bytesStorage = bytes.data();
                    const auto bytesValue = bytes;
                    const auto caller = f->mActors[actor]->getPtr();
                    const auto run = [&] {
                        InPhase phase(Phase::Preparation);
                        return f->commitEquipment(actor, caller, f->prepare(actor, equip),
                            file, bindings, output, bytes, faults);
                    };
                    faults = { FileFault::Create };
                    require(run() == TestPersistenceResult::Rejected, "equipment allocation warmup failed");
                    const auto before = f->snapshot();
                    Trace count;
                    TestPersistenceResult outcome;
                    {
                        Observe observe(count);
                        outcome = run();
                    }
                    require(outcome == TestPersistenceResult::Rejected && count.mTotal > 0 && count.mOutstanding == 0
                            && count.mTrackingOverflow == 0, "equipment commit allocation baseline leaked");
                    for (size_t fail = 1; fail <= count.mTotal; ++fail)
                    {
                        Trace trace;
                        bool rejected = false;
                        faults = {};
                        {
                            Observe observe(trace, fail);
                            try
                            {
                                run();
                            }
                            catch (const std::exception&)
                            {
                                rejected = true;
                            }
                        }
                        if (!rejected || trace.mFailures != 1 || trace.mOutstanding != 0)
                            std::cerr << "equipment commit allocation actor=" << actor << " equip=" << equip
                                      << " fail=" << fail << " injected=" << trace.mFailures
                                      << " outstanding=" << trace.mOutstanding << '\n';
                        require(rejected && trace.mFailures == 1 && trace.mOutstanding == 0
                                && trace.mTrackingOverflow == 0 && trace.visits(Phase::Installation) == 0
                                && trace.visits(Phase::Publication) == 0 && faults.mWrites == 0
                                && !file.failedClosed() && !f->mFailedClosed
                                && output.get() == outputStorage && *output == outputValue
                                && bytes.data() == bytesStorage && bytes == bytesValue
                                && equipmentFileBytes(path) == priorBytes,
                            "equipment commit allocation failure changed prior state/output or leaked");
                        f->unchanged(before);
                        ++failures;
                    }
                    Trace success;
                    faults = {};
                    {
                        Observe observe(success, count.mTotal + 1);
                        outcome = run();
                        output.reset();
                        EquipmentBytes{}.swap(bytes);
                        f.reset();
                    }
                    require(outcome == TestPersistenceResult::Accepted && success.mTotal == count.mTotal
                            && success.mFailures == 0 && success.mOutstanding == 0 && success.mTrackingOverflow == 0
                            && success.allocations(Phase::Installation) == 0
                            && success.allocations(Phase::Publication) == 0 && success.allocations(Phase::Retirement) == 0,
                        "equipment commit allocation retry grew, leaked or allocated after acceptance");
                }
            std::cout << "equipment commit allocation failures=" << failures << " remaining-after-cleanup=0\n";
        }

        explicit PlainEquipmentFixture(std::optional<size_t> restartActor = {})
            : EquipmentRuntime(mContentStore, mWorldService, mScriptService,
                  "synthetic-equipment-runtime-1", { 1, 2, 3 },
                  {{ { ESM::RefId::stringRefId("equipment_actor"), ESM::RefId::stringRefId("equipment_shirt"), 3 },
                      { ESM::RefId::stringRefId("equipment_actor"), ESM::RefId::stringRefId("equipment_shirt"), -5 } }},
                  {}, nullptr, restartActor)
        {
        }

        static void checkItemLocals()
        {
            PlainEquipmentFixture f;
            Compiler::Locals declarations;
            declarations.declare('s', "onpcequip");
            declarations.declare('l', "pcskipequip");
            declarations.declare('f', "untouched");
            const auto script = ESM::RefId::stringRefId("equipment_script");
            const_cast<ESM::Clothing*>(f.mItems[0].get<ESM::Clothing>()->mBase)->mScript = script;
            ESM::Locals values;
            values.mVariables = { { "onpcequip", ESM::Variant(3) }, { "pcskipequip", ESM::Variant(1) },
                { "untouched", ESM::Variant(12.5f) } };
            values.mVariables[0].second.setType(ESM::VT_Int);
            values.mVariables[1].second.setType(ESM::VT_Int);
            for (const auto& item : f.mItems)
                item.getRefData().getLocals() = MWScript::Locals::restore(values, script, declarations);
            const auto item = f.mItems[0];
            auto& locals = item.getRefData().getLocals();
            MWScript::ItemLocalsContext context{ f.mActors[0]->getPtr(), f.mActors[0]->getPtr(),
                [&](const Ptr&, ESM::RefId id) -> const Compiler::Locals& {
                    require(id == script, "Item local service lost script identity");
                    return declarations;
                } };
            require(!MWScript::beginItemUse(item, context) && locals.mShorts[0] == 1 && locals.mLongs[0] == 1,
                "PCSkipEquip did not preserve skip semantics");
            locals.mLongs[0] = 2;
            require(MWScript::beginItemUse(item, context) && locals.mShorts[0] == 0,
                "Only PCSkipEquip 1 should skip; normal use must clear OnPCEquip first");
            MWScript::finishItemUse(item, false, context);
            require(locals.mShorts[0] == 0, "Failed use set OnPCEquip");
            MWScript::finishItemUse(item, true, context);
            require(locals.mShorts[0] == 1, "Successful use did not set OnPCEquip");
            context.mPlayer = f.mActors[1]->getPtr();
            MWScript::unequipItemLocals(item, context);
            require(locals.mShorts[0] == 1, "Foreign player changed equipment locals");
            context.mPlayer = context.mActor;
            auto equipment = f.context(0, 0);
            equipment.mUnsetOnPCEquip = [&](const Ptr& ptr, ESM::RefId) { MWScript::unequipItemLocals(ptr, context); };
            f.mItems[0].getCellRef().setCount(1, f.mScripts);
            f.mInventories[0].equip(InventoryStore::Slot_Shirt, f.mInventories[0].begin(), equipment);
            f.mInventories[0].unequipSlot(InventoryStore::Slot_Shirt, equipment);
            require(locals.mShorts[0] == 0 && locals.mFloats[0] == 12.5f
                    && f.mItems[1].getRefData().getLocals().mShorts[0] == 3,
                "Unequip changed unrelated or another actor's locals");
            std::cout << "shared item locals: skip/use/failed use/actor isolation/stock unequip passed\n";
        }

        ESM::NPC autoNpcContent()
        {
            ESM::Race race;
            race.blank();
            race.mId = ESM::RefId::stringRefId("equipment_race");
            race.mData.mAttributeValues.fill(40);
            for (int i = 0; i < ESM::Attribute::Length; ++i)
                race.mData.setAttribute(ESM::Attribute::indexToRefId(i), false, i == 7 ? 63 : 45);
            race.mData.mBonus[0] = { ESM::Skill::refIdToIndex(ESM::Skill::Restoration), 45 };
            ESM::Class npcClass;
            npcClass.blank();
            npcClass.mId = ESM::RefId::stringRefId("equipment_class");
            npcClass.mData.mAttribute = { 1, 2 };
            npcClass.mData.mSpecialization = ESM::Class::Magic;
            for (int i = 0; i < 5; ++i)
                npcClass.mData.mSkills[i] = { i, i + 10 };
            mStore.insertStatic(npcClass);
            for (int i = 0; i < ESM::Skill::Length; ++i)
            {
                auto* skill = const_cast<ESM::Skill*>(mStore.get<ESM::Skill>().find(ESM::Skill::indexToRefId(i)));
                skill->mData.mAttribute = i % 8;
                skill->mData.mSpecialization = i % 3;
                if (skill->mId == ESM::Skill::Restoration)
                {
                    skill->mSchool.emplace();
                    skill->mSchool->mAutoCalcMax = 1;
                }
            }
            const auto setting = [&](const char* id, ESM::Variant value) {
                ESM::GameSetting gmst;
                gmst.mId = ESM::RefId::stringRefId(id);
                gmst.mValue = value;
                mStore.insertStatic(gmst);
            };
            setting("iAutoSpellTimesCanCast", ESM::Variant(2));
            setting("iAutoSpellAttSkillMin", ESM::Variant(40));
            setting("fAutoSpellChance", ESM::Variant(90.f));
            setting("fEffectCostMult", ESM::Variant(1.f));
            auto* effect = const_cast<ESM::MagicEffect*>(mStore.get<ESM::MagicEffect>().find(ESM::MagicEffect::FortifyAttribute));
            effect->mData.mSchool = ESM::Skill::Restoration;
            effect->mData.mBaseCost = 10;
            ESM::Spell spell;
            spell.blank();
            spell.mData.mType = ESM::Spell::ST_Spell;
            spell.mData.mFlags = ESM::Spell::F_Autocalc;
            spell.mEffects.populate({ { ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Luck,
                ESM::RT_Self, 0, 1, 1, 1 } });
            spell.mId = ESM::RefId::stringRefId("equipment_generated");
            mStore.insertStatic(spell);
            spell.mId = ESM::RefId::stringRefId("equipment_too_costly");
            spell.mEffects.mList[0].mData.mMagnMin = 100;
            spell.mEffects.mList[0].mData.mMagnMax = 100;
            mStore.insertStatic(spell);
            spell.mId = ESM::RefId::stringRefId("equipment_known");
            spell.mData.mFlags = 0;
            spell.mData.mCost = 1;
            mStore.insertStatic(spell);
            spell.mId = ESM::RefId::stringRefId("equipment_power");
            spell.mData.mType = ESM::Spell::ST_Power;
            mStore.insertStatic(spell);
            race.mPowers.mList.push_back(spell.mId);
            ESM::Spell ability;
            ability.blank();
            ability.mId = ESM::RefId::stringRefId("equipment_ability");
            ability.mData.mType = ESM::Spell::ST_Ability;
            ability.mEffects.populate({ { ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Luck,
                ESM::RT_Self, 0, 0, 7, 7 } });
            mStore.insertStatic(ability);
            race.mPowers.mList.push_back(ability.mId);
            mStore.insertStatic(race);
            ESM::NPC npc = *mActors[0]->getPtr().get<ESM::NPC>()->mBase;
            npc.mId = ESM::RefId::stringRefId("equipment_auto_npc");
            npc.mNpdtType = ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS;
            npc.mFlags = ESM::NPC::Female | ESM::NPC::Autocalc;
            npc.mNpdt.mLevel = 4;
            npc.mRace = race.mId;
            npc.mClass = npcClass.mId;
            npc.mSpells.mList = { ESM::RefId::stringRefId("equipment_known") };
            return npc;
        }

        static void checkAutoNpcInitialization()
        {
            PlainEquipmentFixture f;
            f.enableLuck(true, false);
            const auto npc = f.autoNpcContent();
            require(MWMechanics::calcSpellCost(*f.mStore.get<ESM::Spell>().find(
                        ESM::RefId::stringRefId("equipment_known"))) == 1,
                "Fixed-cost stock spells unexpectedly require Environment");
            MWMechanics::NpcStats stats(f.mStore);
            stats.initializeAutoStats(npc, f.mStore, 2.f);
            stats.recalculateMagicka(2.f);
            const std::array<float, 8> attributes{ 48, 58, 61, 50, 50, 49, 49, 65 };
            for (int i = 0; i < ESM::Attribute::Length; ++i)
                require(stats.getAttribute(ESM::Attribute::indexToRefId(i)).getBase() == attributes[i],
                    "Autocalculated NPC attribute differs from stock formula fixture");
            require(stats.getHealth().getCurrent() == 57 && stats.getMagicka().getCurrent() == 116
                    && stats.getFatigue().getCurrent() == 208 && stats.getLevel() == 4
                    && stats.getBaseDisposition() == 48 && stats.getReputation() == 12
                    && stats.getSkill(ESM::Skill::Restoration).getBase() == 50
                    && stats.getSkill(ESM::Skill::Destruction).getBase() == 40
                    && stats.getSkill(ESM::Skill::Block).getBase() == 18,
                "Autocalculated NPC lost class/race skills or dynamic/NPC values");
            const auto selected = [&] {
                return MWMechanics::autoCalcNpcSpells(stats.getSkills(), stats.getAttributes(),
                    f.mStore.get<ESM::Race>().find(npc.mRace), f.mStore);
            };
            require(selected() == std::vector{ ESM::RefId::stringRefId("equipment_generated") },
                "NPC generated spell selection lost eligibility/order");
            auto* chance = const_cast<ESM::GameSetting*>(f.mStore.get<ESM::GameSetting>().find("fAutoSpellChance"));
            chance->mValue = ESM::Variant(200.f);
            require(selected().empty(), "NPC generated spell selection cached another content context's GMST");
            stats.getSpells().add(f.mStore.get<ESM::Spell>().find(ESM::RefId::stringRefId("equipment_ability")), false);
            stats.getSpells().add(f.mStore.get<ESM::Spell>().find(ESM::RefId::stringRefId("equipment_generated")), false);
            auto& active = stats.getActiveSpells();
            for (int refresh = 0; refresh < 2; ++refresh)
            {
                active.activateFortifyLuckAbility(f.mActors[1]->getPtr(), f.mStore, stats);
                require(stats.getAttribute(ESM::Attribute::Luck).getBase() == 72
                        && stats.getAttribute(ESM::Attribute::Luck).getModifier() == 0
                        && stats.getSpells().count() == 2 && std::distance(active.begin(), active.end()) == 1
                        && active.begin()->hasFlag(ESM::ActiveSpells::Flag_SpellStore)
                        && active.begin()->hasFlag(ESM::ActiveSpells::Flag_AffectsBaseValues)
                        && !active.begin()->getItem().isSet() && active.begin()->getEffects().front().mMagnitude == 7
                        && stats.getMagicka().getCurrent() == 116 && stats.getFatigue().getCurrent() == 208,
                    "Passive ability activation lost stock base-stat ownership or applied twice");
            }
            std::cout << "stock auto-NPDT attributes/skills/dynamics and generated spell eligibility verified\n";
        }

        void enableLuck(bool seedRuntimeStats = true, bool autoActor = true)
        {
            for (int i = 0; i < ESM::Attribute::Length; ++i)
            {
                ESM::Attribute attribute;
                attribute.mId = *ESM::Attribute::indexToRefId(i).getIf<ESM::StringRefId>();
                mStore.insertStatic(attribute);
            }
            for (int i = 0; i < ESM::Skill::Length; ++i)
            {
                ESM::Skill skill;
                skill.blank();
                skill.mId = *ESM::Skill::indexToRefId(i).getIf<ESM::StringRefId>();
                mStore.insertStatic(skill);
            }
            ESM::GameSetting multiplier;
            multiplier.mId = ESM::RefId::stringRefId("fNPCbaseMagickaMult");
            multiplier.mValue = ESM::Variant(2.f);
            mStore.insertStatic(multiplier);
            auto* npc = const_cast<ESM::NPC*>(mActors[0]->getPtr().get<ESM::NPC>()->mBase);
            npc->mNpdtType = ESM::NPC::NPC_DEFAULT;
            for (size_t i = 0; i < npc->mNpdt.mAttributes.size(); ++i)
                npc->mNpdt.mAttributes[i] = static_cast<unsigned char>(33 + i);
            for (size_t i = 0; i < npc->mNpdt.mSkills.size(); ++i)
                npc->mNpdt.mSkills[i] = static_cast<unsigned char>(10 + i);
            npc->mNpdt.mHealth = 120;
            npc->mNpdt.mMana = 71;
            npc->mNpdt.mFatigue = 155;
            npc->mNpdt.mLevel = 7;
            npc->mNpdt.mDisposition = 48;
            npc->mNpdt.mReputation = 12;
            ESM::MagicEffect magic;
            magic.blank();
            magic.mId = ESM::MagicEffect::FortifyAttribute;
            magic.mData.mFlags = ESM::MagicEffect::AppliedOnce | ESM::MagicEffect::TargetAttribute;
            mStore.insertStatic(magic);
            ESM::Enchantment enchantment;
            enchantment.blank();
            enchantment.mId = ESM::RefId::stringRefId("equipment_luck");
            enchantment.mData.mType = ESM::Enchantment::ConstantEffect;
            enchantment.mEffects.populate({ { ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Luck,
                ESM::RT_Self, 0, 0, 9, 9 } });
            mStore.insertStatic(enchantment);
            auto* shirt = const_cast<ESM::Clothing*>(mStore.get<ESM::Clothing>().find(ESM::RefId::stringRefId("equipment_shirt")));
            shirt->mEnchant = enchantment.mId;
            if (autoActor)
            {
                const auto autoNpc = autoNpcContent();
                mStore.insertStatic(autoNpc);
                mActors[1]->getPtr().get<ESM::NPC>()->mBase = mStore.get<ESM::NPC>().find(autoNpc.mId);
                ESM::ObjectState actorState;
                mActors[1]->getPtr().getCellRef().writeState(actorState);
                actorState.mRef.mRefID = autoNpc.mId;
                mActors[1]->getPtr().getCellRef() = CellRef(actorState.mRef);
            }
            for (size_t actor = 0; actor < 2; ++actor)
            {
                mNpcStats[actor] = std::make_shared<EquipmentNpcStats>(mActors[actor]->getPtr(), mStore);
                const auto& initialized = mNpcStats[actor]->stats();
                if (actor == 1 && autoActor)
                {
                    require(initialized.getMagicka().getBase() == 116 && initialized.getHealth().getCurrent() == 57
                            && initialized.getFatigue().getCurrent() == 208 && initialized.getLevel() == 4
                            && initialized.getSkill(ESM::Skill::Restoration).getBase() == 50,
                        "Auto NPC equipment context lost stock initialization");
                }
                else
                {
                    require(initialized.getMagicka().getBase() == 71 && initialized.getFatigue().getCurrent() == 155
                            && initialized.getHealth().getCurrent() == 120 && initialized.getLevel() == 7
                            && initialized.getBaseDisposition() == 48 && initialized.getReputation() == 12,
                        "Explicit NPC initialization lost NPDT dynamic or NPC-specific stats");
                    for (int i = 0; i < ESM::Skill::Length; ++i)
                        require(initialized.getSkill(ESM::Skill::indexToRefId(i)).getBase() == 10 + i,
                            "Explicit NPC initialization lost stock skills");
                }
                if (!autoActor && actor == 1)
                    mNpcStats[actor]->mStats.setAttribute(ESM::Attribute::Luck, 65.f);
                if (seedRuntimeStats)
                {
                    auto& stats = mNpcStats[actor]->mStats;
                    for (int i = 0; i < ESM::Attribute::Length; ++i)
                    {
                        const auto id = ESM::Attribute::indexToRefId(i);
                        if (id == ESM::Attribute::Luck)
                            continue;
                        auto attribute = stats.getAttribute(id);
                        // Current Intelligence would no longer admit the generated
                        // spell. Preparation/restart must retain startup membership.
                        attribute.setBase(actor == 1 && id == ESM::Attribute::Intelligence
                            ? 0.25f : 50.f + 13.f * actor + i + 0.25f);
                        attribute.setModifier(1.5f + i);
                        attribute.damage(0.5f + actor);
                        stats.setAttribute(id, attribute, 2.f);
                    }
                    // Include above-maximum magicka and negative fatigue; these
                    // are valid stock dynamic values and must not be clamped.
                    stats.setHealth({ 120.f + actor, -7.f, 88.25f + actor });
                    stats.setMagicka({ 71.f + actor, 5.f, 220.5f + actor });
                    stats.setFatigue({ 155.f + actor, -3.f, -12.5f - actor });
                }
                bindEffects(actor);
            }
        }

        void enableScript()
        {
            ESM::Script script;
            script.blank();
            script.mId = ESM::RefId::stringRefId("equipment_script");
            script.mScriptText = "begin equipment_script\nshort OnPCEquip\nshort PCSkipEquip\nlong counter\nfloat fraction\nend";
            mStore.insertStatic(script);
            MWScript::CompilerContext compiler(MWScript::CompilerContext::Type_Full);
            MWScript::ScriptManager scripts(mStore, compiler, 1);
            mScriptLocals = std::make_shared<const EquipmentScriptLocals>(mStore, script.mId, scripts);
            auto shirt = *mStore.get<ESM::Clothing>().find(ESM::RefId::stringRefId("equipment_shirt"));
            shirt.mId = ESM::RefId::stringRefId("equipment_scripted_shirt");
            shirt.mScript = script.mId;
            mStore.insertStatic(shirt);
            for (size_t actor = 0; actor < 2; ++actor)
                for (auto& node : mInventories[actor].mLists.mClothes.mList)
                {
                    node.mBase = mStore.get<ESM::Clothing>().find(shirt.mId);
                    ESM::ObjectState state;
                    node.mRef.writeState(state);
                    state.mRef.mRefID = shirt.mId;
                    state.mRef.mCount = actor == 0 ? 1 : -1;
                    node.mRef = CellRef(state.mRef);
                    node.mData.setLocals(script, scripts);
                    auto& locals = node.mData.getLocals();
                    locals.mLongs[0] = 123456 + static_cast<int>(actor);
                    locals.mFloats[0] = 2.5f + actor;
                }
        }

        void checkScriptLocals(size_t actor, int onEquip, int skip = 0) const
        {
            const auto& locals = mItems[actor].getRefData().getLocals();
            require(locals.mShorts.size() == 2 && locals.mShorts[0] == onEquip && locals.mShorts[1] == skip
                    && locals.mLongs.size() == 1 && locals.mLongs[0] == 123456 + static_cast<int>(actor)
                    && locals.mFloats.size() == 1 && locals.mFloats[0] == 2.5f + actor,
                "Equipment changed unrelated locals or lost equip/skip consequence");
        }

        void checkLuck(size_t actor, bool equipped) const
        {
            const auto& stats = mNpcStats[actor]->mStats;
            const auto& luck = stats.getAttribute(ESM::Attribute::Luck);
            const auto expected = equipped ? 9.f : 0.f;
            require(luck.getModified() == (actor == 0 ? 40.f : 72.f) + expected
                    && stats.getMagicEffects().getOrDefault(
                        MWMechanics::EffectKey(ESM::MagicEffect::FortifyAttribute, ESM::Attribute::Luck)).getMagnitude() == expected + (actor == 1 ? 7.f : 0.f),
                "Constant effect did not change the intended actor's gameplay attribute");
            const auto& known = stats.getSpells();
            require(known.count() == (actor == 1 ? 4 : 0), "Equipment lost initialized NPC spells");
            if (actor == 1)
                require(known.at(0)->mId == ESM::RefId::stringRefId("equipment_known")
                        && known.at(1)->mId == ESM::RefId::stringRefId("equipment_generated")
                        && known.at(2)->mId == ESM::RefId::stringRefId("equipment_power")
                        && known.at(3)->mId == ESM::RefId::stringRefId("equipment_ability"),
                    "Equipment regenerated/reordered NPC spells from changed runtime stats");
            const auto& spells = stats.getActiveSpells();
            require(std::distance(spells.begin(), spells.end()) == (equipped ? 1 : 0) + (actor == 1 ? 1 : 0),
                "Passive/item effect applied more than once or lost its owner");
            for (const auto& spell : spells)
            {
                require(spell.getCaster() == mActors[actor]->getPtr().getCellRef().getRefNum(),
                    "Constant effect caster identity mismatch");
                if (spell.hasFlag(ESM::ActiveSpells::Flag_SpellStore))
                    require(actor == 1 && spell.getSourceSpellId() == ESM::RefId::stringRefId("equipment_ability")
                            && spell.hasFlag(ESM::ActiveSpells::Flag_AffectsBaseValues) && !spell.getItem().isSet()
                            && spell.getEffects().front().mMagnitude == 7 && luck.getBase() == 72,
                        "Passive ability lost separate base Luck ownership");
                else
                    require(equipped && spell.hasFlag(ESM::ActiveSpells::Flag_Equipment)
                            && !spell.hasFlag(ESM::ActiveSpells::Flag_AffectsBaseValues)
                            && spell.getSourceSpellId() == mInventories[actor].getSlot(InventoryStore::Slot_Shirt)->getCellRef().getRefId()
                            && spell.getItem() == mInventories[actor].getSlot(InventoryStore::Slot_Shirt)->getCellRef().getRefNum()
                            && spell.getEffects().front().mMagnitude == 9 && luck.getModifier() == 9,
                        "Constant effect ownership/item identity mismatch");
            }
            spells.validateConstantFortifyLuck(mActors[actor]->getPtr(), mInventories[actor], mStore, stats);
        }

        static void checkEnchanted(const std::filesystem::path& scratch, bool scripted = false)
        {
            EquipmentScratch directory(scratch);
            PlainEquipmentFixture f;
            f.enableLuck();
            if (scripted)
                f.enableScript();
            f.checkLuck(0, false);
            f.checkLuck(1, false);
            const auto& autoStats = f.mNpcStats[1]->stats();
            require(MWMechanics::autoCalcNpcSpells(autoStats.getSkills(), autoStats.getAttributes(),
                        f.mStore.get<ESM::Race>().find(f.mActors[1]->getPtr().get<ESM::NPC>()->mBase->mRace),
                        f.mStore).empty(),
                "Runtime stat fixture does not distinguish startup spell generation");
            size_t commits = 0;
            for (bool equip : { true, false, true })
                for (size_t actor = 0; actor < 2; ++actor)
                {
                    const auto before = f.snapshot();
                    auto expectedStats = f.mNpcStats[actor]->values();
                    expectedStats.mAttributes[7][1] = equip ? 9.f : 0.f;
                    {
                        auto prepared = f.prepareContinuation(actor, equip);
                        PlainEquipmentValues staged;
                        prepared.exportValues(f.preparationContext(actor), staged);
                        require(staged.mNpcStats == expectedStats,
                            "NPC preparation changed unrelated attributes or dynamic values");
                        f.unchanged(before);
                    }
                    const auto path = scratch / (actor == 0 ? "a.bin" : "b.bin");
                    EquipmentFileSink sink(path);
                    auto command = f.equipmentCommand(actor, equip);
                    const auto e = envelope(f.mActors[actor]->getPtr().getCellRef().getRefNum());
                    const auto ids = referenceIds(f.installedValues(actor));
                    const EquipmentBindings bindings{ e, f.mStore, ids, f.mScriptLocals };
                    std::unique_ptr<const EquipmentSuccess> output;
                    EquipmentBytes bytes;
                    FileFaults faults;
                    require(f.execute({ command.mActor }, command, sink, output, bytes, faults)
                            == TestPersistenceResult::Accepted && output && output->mCommand == command,
                        "Enchanted equipment command failed");
                    f.checkLuck(actor, equip);
                    if (scripted)
                        f.checkScriptLocals(actor, equip ? 1 : 0);
                    require(f.mNpcStats[actor]->values() == expectedStats,
                        "NPC installation changed unrelated attributes or dynamic values");
                    require(output->mLuck == std::optional{ expectedStats.mAttributes[7] },
                        "Owned success lost Luck values");
                    f.unchangedActor(before, 1 - actor);
                    // A mechanics refresh on the same equipped item must not add its modifier again.
                    f.mNpcStats[actor]->mStats.getActiveSpells().updateConstantFortifyLuck(
                        f.mActors[actor]->getPtr(), f.mInventories[actor], f.mStore, f.mNpcStats[actor]->mStats);
                    f.checkLuck(actor, equip);
                    PlainEquipmentValues decoded;
                    decodeEquipment(bytes, bindings, decoded);
                    require(sameValues(decoded, f.installedValues(actor)), "Enchanted save lost gameplay state");
                    ++commits;
                }
            if (scripted)
                for (size_t actor = 0; actor < 2; ++actor)
                {
                    const auto saved = f.installedValues(actor);
                    const auto path = scratch / (actor == 0 ? "a.bin" : "b.bin");
                    PlainEquipmentFixture fresh(actor);
                    fresh.enableLuck(false);
                    fresh.enableScript();
                    const auto e = envelope(saved.mActor);
                    const auto ids = referenceIds(saved);
                    const EquipmentBindings bindings{ e, fresh.mStore, ids, fresh.mScriptLocals };
                    std::unique_ptr<const PlainEquipmentValues> restored;
                    EquipmentBytes bytes;
                    FileFaults faults;
                    require(fresh.restart(actor, path, ids, restored, bytes, faults) == FileReadResult::Read
                            && sameValues(*restored, saved) && sameValues(fresh.installedValues(actor), saved),
                        "Scripted restart lost stats/locals");
                    fresh.checkLuck(actor, true);
                    fresh.checkScriptLocals(actor, 1);
                    fresh.mItems[actor].getRefData().getLocals().mShorts[1] = 1;
                    {
                        const auto before = fresh.snapshot();
                        auto skipped = fresh.prepareContinuation(actor, true);
                        require(skipped.result().mSkipped && skipped.result().mSlots[InventoryStore::Slot_Shirt] == saved.mSlots[InventoryStore::Slot_Shirt]
                                && skipped.result().mEffects.empty(), "Equipped skip lost its existing equipment");
                        fresh.unchanged(before);
                    }
                    fresh.mItems[actor].getRefData().getLocals().mShorts[1] = 0;
                    require(fresh.mActorEffects[actor].mListener.mCalls == 0
                            && fresh.mActorEffects[actor].mNotifications.empty(), "Restart replayed effects");
                    std::unique_ptr<const EquipmentSuccess> output;
                    faults = {};
                    require(fresh.luckCommand(actor, false, path, output, bytes, faults) == TestPersistenceResult::Accepted,
                        "Scripted restart unequip failed");
                    fresh.checkScriptLocals(actor, 0);
                    // Seed the script's skip flag; this test does not run script instructions.
                    fresh.mItems[actor].getRefData().getLocals().mShorts[1] = 1;
                    const auto before = fresh.snapshot();
                    const auto calls = fresh.mActorEffects[actor].mListener.mCalls;
                    const auto stats = fresh.mNpcStats[actor]->values();
                    auto prepared = fresh.prepareContinuation(actor, true);
                    require(prepared.result().mSkipped && prepared.result().mEffects.empty(),
                        "Skipped preparation claimed an equipment change");
                    fresh.unchanged(before);
                    faults = {};
                    require(fresh.luckCommand(actor, true, path, output, bytes, faults) == TestPersistenceResult::Accepted
                            && output->mSkipped && output->mShirt == InventoryInstanceId{}
                            && fresh.mActorEffects[actor].mListener.mCalls == calls
                            && fresh.mNpcStats[actor]->values() == stats, "Skip claimed an equipment change");
                    fresh.checkScriptLocals(actor, 1, 1);
                    fresh.checkLuck(actor, false);
                    fresh.unchangedActor(before, 1 - actor);
                    PlainEquipmentValues decoded;
                    decodeEquipment(bytes, bindings, decoded);
                    require(sameValues(decoded, fresh.installedValues(actor)), "Skipped save lost locals");
                }
            if (scripted)
                std::cout << "scripted actors restored=2; equipped and unequipped skips preserve equipment/effects/locals\n";
            std::cout << "constant Fortify Luck: explicit actor A 40->49->40->49, auto actor B ability 65+7=72->81->72->81; isolated commits="
                << commits << '\n';
        }

        TestPersistenceResult luckCommand(size_t actor, bool equip, const std::filesystem::path& path,
            std::unique_ptr<const EquipmentSuccess>& output, EquipmentBytes& bytes, FileFaults& faults)
        {
            EquipmentFileSink sink(path);
            const auto command = equipmentCommand(actor, equip);
            return execute({ command.mActor }, command, sink, output, bytes, faults);
        }

        static void checkEnchantedGuards(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            const auto path = scratch / "guards.bin";
            size_t rejected = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (int test = 0; test < (actor == 0 ? 12 : 20); ++test)
                {
                    PlainEquipmentFixture f;
                    f.enableLuck();
                    std::unique_ptr<const EquipmentSuccess> output;
                    EquipmentBytes bytes;
                    FileFaults faults;
                    require(f.luckCommand(actor, true, path, output, bytes, faults) == TestPersistenceResult::Accepted,
                        "Enchanted guard setup failed");
                    const auto priorBytes = bytes;
                    const auto* priorOutput = output.get();
                    const auto priorValue = *output;
                    const auto* priorStorage = bytes.data();
                    const auto e = envelope(f.mActors[actor]->getPtr().getCellRef().getRefNum());
                    const auto ids = referenceIds(f.installedValues(actor));
                    EquipmentFileSink sink(path);
                    auto command = f.equipmentCommand(actor, false);
                    auto caller = EquipmentCaller{ command.mActor };
                    auto prepared = f.prepare(actor, false);
                    auto* enchantment = const_cast<ESM::Enchantment*>(f.mStore.get<ESM::Enchantment>().find(
                        ESM::RefId::stringRefId("equipment_luck")));
                    switch (test)
                    {
                        case 0: caller.mActor = ownedId(f.mActors[1 - actor]->getPtr().getCellRef().getRefNum()); break;
                        case 1: --command.mExpectedRevision; break;
                        case 2: enchantment->mEffects.mList.front().mData.mMagnMax = 10; break;
                        case 3: enchantment->mEffects.mList.front().mData.mRange = ESM::RT_Target; break;
                        case 4: enchantment->mEffects.mList.front().mData.mAttribute = ESM::Attribute::Strength; break;
                        case 5: f.mNpcStats[actor]->mStats.setAttribute(ESM::Attribute::Luck, 80.f); break;
                        case 6: f.mNpcStats[actor]->mStats.getActiveSpells() = MWMechanics::ActiveSpells{}; break;
                        case 7: f.mNpcStats[actor]->mStats.getMagicEffects().add(
                            { ESM::MagicEffect::FortifyAttribute, ESM::Attribute::Luck }, MWMechanics::EffectParam(1)); break;
                        case 8: f.mNpcStats[actor] = f.mNpcStats[1 - actor]; break;
                        case 9: f.mNpcStats[actor]->mStats.setAttribute(ESM::Attribute::Speed, 83.f); break;
                        case 10: f.mNpcStats[actor]->mStats.setMagicka({ 79.f, 2.f, 11.f }); break;
                        case 11: f.mNpcStats[actor]->mStats.getSpells().setSelectedSpell(
                            ESM::RefId::stringRefId("equipment_known")); break;
                        case 12: f.mNpcStats[actor]->mStats.getSpells().clear(false); break;
                        case 13:
                        case 14:
                        {
                            auto* ability = const_cast<ESM::Spell*>(f.mStore.get<ESM::Spell>().find(
                                ESM::RefId::stringRefId("equipment_ability")));
                            if (test == 13) ability->mEffects.mList.front().mData.mMagnMax = 8;
                            else ability->mEffects.mList.front().mData.mRange = ESM::RT_Target;
                            break;
                        }
                        case 15:
                            const_cast<ESM::Race*>(f.mStore.get<ESM::Race>().find(
                                ESM::RefId::stringRefId("equipment_race")))->mPowers.mList.pop_back();
                            break;
                        default:
                        {
                            auto& active = f.mNpcStats[actor]->mStats.getActiveSpells();
                            ESM::ActiveSpells state;
                            active.writeState(state);
                            auto& ability = state.mSpells.front();
                            require(ability.mSourceSpellId == ESM::RefId::stringRefId("equipment_ability"),
                                "Guard fixture lost passive ability");
                            if (test == 16) ability.mCaster = f.mActors[0]->getPtr().getCellRef().getRefNum();
                            if (test == 17) ability.mItem = state.mSpells.back().mItem;
                            if (test == 18) state.mSpells.push_back(ability);
                            if (test == 19) ability.mEffects.front().mFlags = ESM::ActiveEffect::Flag_Applied;
                            active = MWMechanics::ActiveSpells{};
                            active.readState(state);
                            break;
                        }
                    }
                    const auto before = f.snapshot();
                    faults = {};
                    bool caught = false;
                    try
                    {
                        if (test >= 5 && test <= 12)
                        {
                            std::unique_ptr<const PlainEquipmentResult> internal;
                            f.commitEquipment(actor, f.mActors[actor]->getPtr(), std::move(prepared), sink,
                                { e, f.mStore, ids }, internal, bytes, faults);
                        }
                        else
                            executeEquipment(f, caller, command, sink, { e, f.mStore, ids }, output, bytes, faults);
                    }
                    catch (const std::invalid_argument&) { caught = true; }
                    if (!caught)
                        std::cerr << "enchanted guard accepted actor=" << actor << " case=" << test << '\n';
                    require(caught && output.get() == priorOutput && *output == priorValue && bytes == priorBytes
                            && bytes.data() == priorStorage && faults.mWrites == 0 && equipmentFileBytes(path) == priorBytes,
                        "Enchanted validation failure changed publication/file");
                    f.unchanged(before);
                    ++rejected;
                }
            // Version 1 stays plain; the NPC format cannot lie about the consequence.
            PlainEquipmentFixture f;
            f.enableLuck();
            const auto good = f.installedValues(1);
            const auto e = envelope(good.mActor);
            const auto ids = referenceIds(good);
            EquipmentBytes encoded;
            encodeEquipment(good, { e, f.mStore, ids }, encoded);
            for (int test = 0; test < 11; ++test)
            {
                auto bad = good;
                if (test == 0) bad.mNpcStats.reset();
                if (test == 1) bad.mNpcStats->mAttributes[7][1] = 9;
                if (test == 2) bad.mNpcStats->mAttributes[7][0] = std::numeric_limits<float>::quiet_NaN();
                if (test == 3) bad.mNpcStats->mAttributes[0][2] = -1;
                if (test == 4) bad.mNpcStats->mDynamic[1][2] = std::numeric_limits<float>::infinity();
                if (test == 5) bad.mNpcStats->mDynamic[0][2] = 0;
                if (test == 6) bad.mNpcStats->mSpells[0] = bad.mNpcStats->mSpells[1];
                if (test == 7) bad.mNpcStats->mSpells[1] = {};
                if (test == 8) bad.mNpcStats->mSpells[0] = ESM::RefId::stringRefId("missing_equipment_spell");
                if (test == 9) bad.mNpcStats->mAbilityMagnitude = 0;
                if (test == 10)
                {
                    bad.mNpcStats->mSpells[3] = {};
                    bad.mNpcStats->mAbilityMagnitude = 0;
                }
                auto output = encoded;
                bool caught = false;
                try { encodeEquipment(bad, { e, f.mStore, ids }, output); }
                catch (const std::invalid_argument&) { caught = true; }
                require(caught && output == encoded, "Invalid NPC stat save was encoded");
                ++rejected;
            }
            for (int test = 0; test < 13; ++test)
            {
                auto bad = encoded;
                const std::string tag = test >= 10 ? "ABMG" : test == 9 || test < 3 ? "FVER" : test == 3 ? "ATTR"
                    : test < 6 ? "DYNA" : test == 7 ? "KSPL" : "SCNT";
                const auto it = std::search(bad.begin(), bad.end(), tag.begin(), tag.end());
                require(it != bad.end(), "Missing enchanted codec fixture field");
                const auto offset = static_cast<size_t>(it - bad.begin()) + 8;
                if (test < 3 || test == 9)
                    bad[offset] = static_cast<char>(test == 9 ? 4 : test + 1); // No inferred migration from formats 2/3/4.
                else if (test == 11)
                    bad[offset - 8] = 'X'; // The applied contribution is mandatory.
                else if (test >= 10)
                {
                    const auto number = std::bit_cast<uint32_t>(test == 10 ? 0.f : std::numeric_limits<float>::quiet_NaN());
                    for (size_t byte = 0; byte < 4; ++byte)
                        bad[offset + byte] = static_cast<char>(number >> (8 * byte));
                }
                else if (test == 7)
                    bad[offset + 1] = '!'; // Unknown IDs must not be interned.
                else
                {
                    const auto number = test >= 6 ? (test == 6 ? 257u : 2u)
                        : std::bit_cast<uint32_t>(test == 3 ? 9.f
                            : test == 4 ? std::numeric_limits<float>::infinity() : 0.f);
                    const auto fieldOffset = test >= 6 ? 0 : test == 3 ? 7 * 12 + 4 : test == 4 ? 12 + 8 : 8;
                    for (size_t byte = 0; byte < 4; ++byte)
                        bad[offset + fieldOffset + byte] = static_cast<char>(number >> (8 * byte));
                }
                auto output = good;
                const auto* storage = output.mObjects.data();
                bool caught = false;
                try { decodeEquipment(bad, { e, f.mStore, ids }, output); }
                catch (const std::invalid_argument&) { caught = true; }
                require(caught && sameValues(output, good) && output.mObjects.data() == storage,
                    "Enchanted version/consequence byte rejection changed output");
                ++rejected;
            }
            // With no equipped effect, ownership must come from the stat
            // context itself, never from an ActiveSpells caster as a proxy.
            for (int test = 0; test < 4; ++test)
            {
                PlainEquipmentFixture owner;
                owner.enableLuck();
                const auto actor = owner.mActors[0]->getPtr();
                if (test == 0)
                    owner.mNpcStats[0] = owner.mNpcStats[1];
                if (test == 1)
                    actor.getCellRef().setRefNum({ 900, -1 });
                if (test == 2)
                    const_cast<ESM::NPC*>(actor.get<ESM::NPC>()->mBase)->mNpdtType
                        = ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS;
                if (test == 3)
                    const_cast<ESM::GameSetting*>(owner.mStore.get<ESM::GameSetting>().find("fNPCbaseMagickaMult"))
                        ->mValue.setFloat(3.f);
                const auto before = owner.snapshot();
                bool caught = false;
                try { owner.mNpcStats[0]->validate(actor, owner.mStore); }
                catch (const std::invalid_argument&) { caught = true; }
                require(caught, "Unequipped NPC stat context accepted changed owner/content");
                owner.unchanged(before);
                ++rejected;
            }
            for (int test = 0; test < 5; ++test)
            {
                PlainEquipmentFixture owner;
                owner.enableLuck();
                const auto actor = owner.mActors[1]->getPtr();
                auto* npc = const_cast<ESM::NPC*>(actor.get<ESM::NPC>()->mBase);
                if (test == 0) npc->mRace = {};
                if (test == 1) npc->mClass = {};
                if (test == 2) npc->mSpells.mList.push_back(ESM::RefId::stringRefId("missing_equipment_spell"));
                if (test == 3)
                    const_cast<ESM::Spell*>(owner.mStore.get<ESM::Spell>().find(
                        ESM::RefId::stringRefId("equipment_power")))->mData.mType = ESM::Spell::ST_Ability;
                if (test == 4) npc->mNpdt.mLevel = 0;
                const auto before = owner.snapshot();
                bool caught = false;
                try { EquipmentNpcStats candidate(actor, owner.mStore); }
                catch (const std::invalid_argument&) { caught = true; }
                require(caught, "Auto NPC silently omitted required initialization or entered death services");
                owner.unchanged(before);
                ++rejected;
            }
            // Reuse restart staging/installation: no new recovery fixture or
            // rollback path for saved-base mismatch and stale dynamic stats.
            for (int test = 0; test < 5; ++test)
            {
                const bool invalidSaved = test == 0 || test == 3;
                PlainEquipmentFixture fresh(1);
                fresh.enableLuck(false);
                auto saved = good;
                if (test == 3)
                    saved.mNpcStats->mSpells[1] = ESM::RefId::stringRefId("equipment_too_costly");
                if (test == 0)
                {
                    auto npc = *fresh.mActors[1]->getPtr().get<ESM::NPC>()->mBase;
                    npc.mId = ESM::RefId::stringRefId("other_equipment_npc");
                    fresh.mStore.insertStatic(npc);
                    saved.mNpcStats->mBase = npc.mId;
                }
                const auto savedIds = referenceIds(saved);
                const EquipmentBindings bindings{ e, fresh.mStore, savedIds };
                auto detached = std::make_unique<const RestoredPlainEquipment>(
                    RestoredPlainEquipment::restore(saved, fresh.mStore, saved.mActor));
                const auto witness = fresh.restartBindings(saved.mLastGenerated);
                std::unique_ptr<RestartInstallation> staged;
                auto output = std::make_unique<const PlainEquipmentValues>(good);
                const auto* outputStorage = output.get();
                EquipmentBytes accepted, bytes{ 'o', 'l', 'd' };
                encodeEquipment(saved, bindings, accepted);
                const auto acceptedValue = accepted;
                const auto* acceptedStorage = accepted.data();
                const auto* bytesStorage = bytes.data();
                if (!invalidSaved)
                {
                    staged = fresh.stageRestart(1, fresh.mActors[1]->getPtr(), bindings, witness, detached);
                    if (test == 1)
                        fresh.mNpcStats[1]->mStats.setFatigue({ 100.f, 3.f, -4.f });
                    else if (test == 2)
                        staged->mNpcStats = fresh.mNpcStats[0];
                    else
                    {
                        auto& effect = const_cast<ESM::Spell*>(fresh.mStore.get<ESM::Spell>().find(
                            ESM::RefId::stringRefId("equipment_ability")))->mEffects.mList.front().mData;
                        effect.mMagnMin = effect.mMagnMax = 8;
                    }
                }
                const auto before = fresh.snapshot();
                bool caught = false;
                try
                {
                    if (invalidSaved)
                        fresh.stageRestart(1, fresh.mActors[1]->getPtr(), bindings, witness, detached);
                    else
                        fresh.installRestart(1, fresh.mActors[1]->getPtr(), bindings, staged, accepted, output, bytes);
                }
                catch (const std::invalid_argument&) { caught = true; }
                require(caught && (invalidSaved ? static_cast<bool>(detached) : static_cast<bool>(staged))
                        && output.get() == outputStorage && sameValues(*output, good)
                        && accepted == acceptedValue && accepted.data() == acceptedStorage
                        && bytes == EquipmentBytes{ 'o', 'l', 'd' } && bytes.data() == bytesStorage,
                    "NPC restart rejection consumed input or changed publication");
                fresh.unchanged(before);
                ++rejected;
            }
            std::cout << "enchanted preparation/content/actor/stat/save rejections=" << rejected << '\n';
        }

        static void checkScriptedGuards(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            const auto path = scratch / "guards.bin";
            size_t rejected = 0;
            for (int test = 0; test < 8; ++test)
            {
                PlainEquipmentFixture f;
                f.enableLuck();
                f.enableScript();
                auto prepared = f.prepareContinuation(1, true);
                auto& locals = f.mItems[1].getRefData().getLocals();
                switch (test)
                {
                    case 0: f.mScriptLocals.reset(); break;
                    case 1: locals.mShorts.pop_back(); break;
                    case 2: locals = MWScript::Locals{}; break;
                    case 3: locals.mFloats[0] = std::numeric_limits<float>::infinity(); break;
                    case 4: locals.mLongs[0] += 1; break; // stale isolated local value
                    case 5:
                        const_cast<ESM::Script*>(f.mStore.get<ESM::Script>().find(
                            ESM::RefId::stringRefId("equipment_script")))->mScriptText += "\n; changed";
                        break;
                    case 6: f.mItems[1].getCellRef() = f.mItems[1].getCellRef().copyWithCount(-2); break;
                    case 7:
                        f.mItems[1].get<ESM::Clothing>()->mBase
                            = f.mStore.get<ESM::Clothing>().find(ESM::RefId::stringRefId("equipment_shirt"));
                        break;
                }
                const auto before = f.snapshot();
                auto prior = std::make_unique<const PlainEquipmentResult>(prepared.result());
                const auto* storage = prior.get();
                EquipmentBytes bytes{ 'o', 'l', 'd' };
                const auto* byteStorage = bytes.data();
                const auto e = envelope(f.mActors[1]->getPtr().getCellRef().getRefNum());
                // Empty known IDs are enough: revalidation must fail before encoding.
                const EquipmentBindings bindings{ e, f.mStore, {}, f.mScriptLocals };
                EquipmentFileSink sink(path);
                FileFaults faults;
                bool caught = false;
                try { f.commitEquipment(1, f.mActors[1]->getPtr(), std::move(prepared), sink, bindings, prior, bytes, faults); }
                catch (const std::invalid_argument&) { caught = true; }
                require(caught && prior.get() == storage && bytes.data() == byteStorage && bytes == EquipmentBytes{ 'o', 'l', 'd' }
                        && faults.mWrites == 0, "Script local revalidation published or persisted a rejected operation");
                f.unchanged(before);
                ++rejected;
            }
            PlainEquipmentFixture f;
            f.enableLuck();
            f.enableScript();
            const auto good = f.installedValues(1);
            const auto ids = referenceIds(good);
            const auto e = envelope(good.mActor);
            const EquipmentBindings bindings{ e, f.mStore, ids, f.mScriptLocals };
            EquipmentBytes encoded;
            encodeEquipment(good, bindings, encoded);
            for (int test = 0; test < 8; ++test)
            {
                auto bad = encoded;
                const auto tag = test == 0 ? ESM::fourCC("FVER") : test == 1 ? ESM::fourCC("HLOC")
                    : test < 4 ? ESM::fourCC("LOCA") : test < 6 ? ESM::fourCC("INTV") : ESM::fourCC("FLTV");
                const auto field = fieldAt(bad, tag);
                switch (test)
                {
                    case 0: putNumber(bad, field.mData, NpcEquipmentFormatVersion); break;
                    case 1: bad[field.mData] = 0; break;
                    case 2: bad[field.mData] = '!'; break;
                    case 3: putNumber(bad, field.mData - 4, 127); break;
                    case 4: bad[field.mData - 8] = 'X'; break;
                    case 5: putNumber(bad, field.mData, 65536); break;
                    case 6: putNumber(bad, field.mData, std::bit_cast<uint32_t>(std::numeric_limits<float>::infinity())); break;
                }
                auto output = good;
                const auto* storage = output.mObjects.data();
                auto supplied = bindings;
                if (test == 7) supplied.mScriptLocals.reset();
                bool caught = false;
                Allocations::Trace trace;
                {
                    Allocations::Observe observe(trace);
                    try { decodeEquipment(bad, supplied, output); }
                    catch (const std::invalid_argument&) { caught = true; }
                }
                require(caught && output.mObjects.data() == storage && sameValues(output, good)
                        && trace.mTotal <= 1 && trace.mOutstanding == 0,
                    "Scripted preflight allocated external data or changed retained output");
                ++rejected;
            }
            auto bad = good;
            std::swap(bad.mObjects[0].mLocals.mVariables[0], bad.mObjects[0].mLocals.mVariables[1]);
            EquipmentBytes retained{ 'o', 'l', 'd' };
            bool caught = false;
            try { encodeEquipment(bad, bindings, retained); }
            catch (const std::invalid_argument&) { caught = true; }
            require(caught && retained == EquipmentBytes{ 'o', 'l', 'd' }, "Noncanonical locals encoded");
            std::cout << "scripted local/binding/codec atomic rejections=" << rejected + 1 << '\n';
        }

        static void checkEnchantedDurability(const std::filesystem::path& scratch, bool scripted = false)
        {
            EquipmentScratch directory(scratch);
            const auto path = scratch / "durable.bin";
            size_t failures = 0, recoveries = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                    for (auto failure : { FileFault::Flush, FileFault::ReplaceError, FileFault::AfterReplace })
                    {
                        PlainEquipmentValues prior, proposed;
                        EquipmentBytes actual;
                        bool restoredEquipped = false;
                        {
                            PlainEquipmentFixture f;
                            f.enableLuck();
                            if (scripted)
                                f.enableScript();
                            std::unique_ptr<const EquipmentSuccess> output;
                            EquipmentBytes bytes;
                            FileFaults faults;
                            // Ensure both possible recovered files are complete NPC stat states.
                            if (equip)
                            {
                                require(f.luckCommand(actor, true, path, output, bytes, faults) == TestPersistenceResult::Accepted,
                                    "Enchanted durability setup equip failed");
                                faults = {};
                                require(f.luckCommand(actor, false, path, output, bytes, faults) == TestPersistenceResult::Accepted,
                                    "Enchanted durability setup unequip failed");
                            }
                            else
                                require(f.luckCommand(actor, true, path, output, bytes, faults) == TestPersistenceResult::Accepted,
                                    "Enchanted durability setup failed");
                            if (scripted && equip)
                            {
                                // Persist the script's preexisting skip flag before testing its use.
                                f.mItems[actor].getRefData().getLocals().mShorts[1] = 1;
                                const auto initial = f.installedValues(actor);
                                const auto e = envelope(initial.mActor);
                                const auto ids = referenceIds(initial);
                                EquipmentFileSink seed(path);
                                faults = {};
                                require(seed.write(initial, { e, f.mStore, ids, f.mScriptLocals }, bytes, faults)
                                        == TestPersistenceResult::Accepted, "Skip durability seed failed");
                            }
                            prior = f.installedValues(actor);
                            const auto command = f.equipmentCommand(actor, equip);
                            const auto item = f.mWorld.getPtr({ command.mItem.mIndex, command.mItem.mContentFile });
                            auto prepared = PreparedPlainEquipment::prepare(
                                ContainerStoreResolution(f.mInventories[actor], f.mActors[actor]->getPtr()), item,
                                item.getCellRef().getRefNum(), f.mWorld.getPtrRegistryRevision(), equip, f.preparationContext(actor));
                            prepared.exportValues(f.preparationContext(actor), proposed);
                            const auto before = f.snapshot();
                            const auto* outputStorage = output.get();
                            const auto outputValue = *output;
                            const auto* bytesStorage = bytes.data();
                            const auto priorBytes = bytes;
                            faults = { failure, 17 };
                            const auto outcome = f.luckCommand(actor, equip, path, output, bytes, faults);
                            require(outcome == (failure == FileFault::Flush ? TestPersistenceResult::Rejected : TestPersistenceResult::Uncertain)
                                    && output.get() == outputStorage && *output == outputValue
                                    && bytes.data() == bytesStorage && bytes == priorBytes,
                                "Failed enchanted durability published success");
                            f.unchanged(before);
                            f.checkLuck(actor, !equip);
                            require(!std::filesystem::exists(path.string() + ".tmp"), "Enchanted failure left staging file");
                            ++failures;
                            if (failure == FileFault::Flush)
                            {
                                require(equipmentFileBytes(path) == priorBytes, "Safe failure replaced enchanted save");
                                faults = {};
                                require(f.luckCommand(actor, equip, path, output, bytes, faults) == TestPersistenceResult::Accepted,
                                    "Safe enchanted retry failed");
                                f.checkLuck(actor, equip && !scripted);
                            }
                            else
                            {
                                for (size_t blockedActor = 0; blockedActor < 2; ++blockedActor)
                                {
                                    const auto blocked = f.equipmentCommand(blockedActor, blockedActor == actor ? equip : true);
                                    EquipmentFileSink freshSink(path);
                                    const auto e = envelope(f.mActors[blockedActor]->getPtr().getCellRef().getRefNum());
                                    const auto ids = referenceIds(f.installedValues(blockedActor));
                                    faults = {};
                                    require(executeEquipment(f, { blocked.mActor }, blocked, freshSink,
                                                { e, f.mStore, ids, f.mScriptLocals }, output, bytes, faults) == TestPersistenceResult::Uncertain
                                            && faults.mWrites == 0, "Uncertain enchanted fixture accepted another command");
                                }
                                f.unchanged(before);
                            }
                            actual = equipmentFileBytes(path);
                            restoredEquipped = failure == FileFault::ReplaceError ? !equip : equip && !scripted;
                        } // Destroy all old actors, stats, preparations and sinks before recovery.
                        PlainEquipmentFixture fresh(actor);
                        fresh.enableLuck(false);
                        if (scripted)
                            fresh.enableScript();
                        const auto expected = failure == FileFault::ReplaceError ? prior : proposed;
                        require(fresh.mNpcStats[actor]->values() != *expected.mNpcStats,
                            "Restart fixture accidentally contains the saved runtime stats");
                        const auto e = envelope(expected.mActor);
                        const auto ids = referenceIds(expected);
                        const EquipmentBindings bindings{ e, fresh.mStore, ids, fresh.mScriptLocals };
                        const auto witness = fresh.restartBindings(expected.mLastGenerated);
                        std::unique_ptr<const PlainEquipmentValues> restored;
                        EquipmentBytes bytes;
                        FileFaults faults;
                        const auto other = fresh.snapshot();
                        require(fresh.restartEquipment(actor, fresh.mActors[actor]->getPtr(), path, bindings, witness,
                                    restored, bytes, faults) == FileReadResult::Read
                                && sameValues(*restored, expected) && sameValues(fresh.installedValues(actor), expected)
                                && bytes == actual && fresh.mActorEffects[actor].mListener.mCalls == 0
                                && fresh.mActorEffects[actor].mNotifications.empty(),
                            "Enchanted restart changed durable consequence or replayed publication");
                        fresh.checkLuck(actor, restoredEquipped);
                        fresh.unchangedActor(other, 1 - actor);
                        std::unique_ptr<const EquipmentSuccess> output;
                        faults = {};
                        require(fresh.luckCommand(actor, !restoredEquipped, path, output, bytes, faults)
                                == TestPersistenceResult::Accepted, "Enchanted recovery continuation failed");
                        fresh.checkLuck(actor, !restoredEquipped && !(scripted && equip));
                        if (scripted && equip)
                        {
                            require(output->mSkipped, "Recovered skip incorrectly claimed equip");
                            fresh.checkScriptLocals(actor, 1, 1);
                        }
                        ++recoveries;
                    }
            std::cout << "enchanted durability failures=" << failures << " fresh recoveries/continuations=" << recoveries << '\n';
        }

        static void checkEnchantedAllocations(const std::filesystem::path& scratch, bool scripted = false)
        {
            using namespace Allocations;
            EquipmentScratch directory(scratch);
            const auto path = scratch / "allocations.bin";
            size_t failures = 0, retries = 0;
            // Equip and unequip differ in effect insertion/removal; restart owns
            // a newly reconstructed stats object. Sweep each new path once.
            for (int mode = 0; mode < (scripted ? 4 : 3); ++mode)
            {
                size_t allocations = 0;
                for (size_t fail = 0; fail <= allocations + 1; ++fail)
                {
                    auto f = std::make_unique<PlainEquipmentFixture>();
                    f->enableLuck();
                    if (scripted)
                        f->enableScript();
                    std::unique_ptr<const EquipmentSuccess> output;
                    EquipmentBytes bytes;
                    FileFaults faults;
                    require(f->luckCommand(1, true, path, output, bytes, faults) == TestPersistenceResult::Accepted,
                        "Allocation fixture initial equip failed");
                    if (mode == 0 || mode == 3)
                    {
                        faults = {};
                        require(f->luckCommand(1, false, path, output, bytes, faults) == TestPersistenceResult::Accepted,
                            "Allocation fixture initial unequip failed");
                    }
                    if (mode == 3)
                        f->mItems[1].getRefData().getLocals().mShorts[1] = 1;
                    const auto saved = f->installedValues(1);
                    const auto persisted = equipmentFileBytes(path);
                    if (mode == 2)
                    {
                        f.reset();
                        f = std::make_unique<PlainEquipmentFixture>(1);
                        f->enableLuck(false);
                        if (scripted)
                            f->enableScript();
                    }
                    const auto before = f->snapshot();
                    const auto* outputStorage = output.get();
                    const auto outputValue = *output;
                    const auto oldBytes = bytes;
                    const auto* bytesStorage = bytes.data();
                    const auto ids = referenceIds(saved);
                    std::unique_ptr<const PlainEquipmentValues> restored;
                    faults = {};
                    Trace trace;
                    bool caught = false;
                    char error[256]{};
                    {
                        Observe observe(trace, fail);
                        try
                        {
                            if (mode == 2)
                            {
                                if (f->restart(1, path, ids, restored, bytes, faults) != FileReadResult::Read)
                                    throw std::runtime_error("Allocation restart I/O failure");
                            }
                            else if (f->luckCommand(1, mode != 1, path, output, bytes, faults) != TestPersistenceResult::Accepted)
                                throw std::runtime_error("Allocation command I/O failure");
                        }
                        catch (const std::exception& e) { caught = true; std::snprintf(error, sizeof(error), "%s", e.what()); }
                        if (!caught)
                        {
                            f->checkLuck(1, mode == 0 || mode == 2);
                            if (scripted)
                                f->checkScriptLocals(1, mode == 1 ? 0 : 1, mode == 3 ? 1 : 0);
                            if (mode == 2)
                                require(f->mNpcStats[1]->values() == *saved.mNpcStats,
                                    "Allocation recovery lost saved NPC stats");
                            output.reset();
                            restored.reset();
                            EquipmentBytes{}.swap(bytes);
                            f.reset();
                        }
                    }
                    if (fail == 0)
                        allocations = trace.mTotal;
                    if (trace.mOutstanding != 0)
                        std::cerr << "allocation mode=" << mode << " fail=" << fail << " outstanding=" << trace.mOutstanding
                                  << " caught=" << caught << " error=" << error << '\n';
                    require(trace.mOutstanding == 0 && trace.mTrackingOverflow == 0,
                        "Enchanted allocation rejection/cleanup leaked owned state");
                    if (fail > 0 && fail <= allocations)
                    {
                        require(caught && trace.mFailures == 1 && !restored && output.get() == outputStorage
                                && *output == outputValue && bytes.data() == bytesStorage && bytes == oldBytes
                                && equipmentFileBytes(path) == persisted && trace.visits(Phase::Installation) == 0
                                && trace.visits(Phase::Publication) == 0,
                            "Enchanted allocation failure changed canonical state, file or success");
                        f->unchanged(before);
                        require(!std::filesystem::exists(path.string() + ".tmp"), "Allocation failure left temporary file");
                        ++failures;
                    }
                    else
                    {
                        require(!caught && trace.mFailures == 0 && trace.mTotal == allocations
                                && trace.allocations(Phase::Installation) == 0 && trace.allocations(Phase::Publication) == 0
                                && trace.allocations(Phase::Retirement) == 0,
                            "Enchanted success allocated after durable acceptance");
                        ++retries;
                    }
                }
            }
            std::cout << "enchanted individually failed allocations=" << failures
                << " successful end-of-sweep retries=" << retries << " remaining-after-cleanup=0\n";
        }

        InventoryStoreEquipmentContext context(size_t actor, size_t player)
        {
            return { { mStore,
                         [this](const Ptr& item) {
                             mWorld.registerPtr(item);
                             mEvents.emplace_back("register");
                         },
                         [this](const Ptr& item, int count) {
                             item.getCellRef().setCount(
                                 ContainerStore::subtractItems(item.getCellRef().getCount(false), count), mScripts);
                             mEvents.emplace_back("remove");
                         },
                         [this](const Ptr& item) {
                             item.getCellRef().setCount(0, mScripts);
                             mEvents.emplace_back("cleanup");
                         } },
                mActors[actor]->getPtr(), mActors[player]->getPtr(),
                [](const Ptr&, const ESM::RefId&) { throw std::runtime_error("unexpected script effect"); },
                [this, actor](const Ptr& owner) {
                    require(owner == mActors[actor]->getPtr(), "wrong equipment effect owner");
                    mEvents.emplace_back("equipment");
                } };
        }

        void checkSeam()
        {
            for (size_t i = 0; i < 2; ++i)
            {
                auto& inventory = mInventories[i];
                const auto ctx = context(i, i);
                const auto otherCount = mItems[1 - i].getCellRef().getCount(false);
                const auto item = inventory.begin();
                mEvents.clear();
                inventory.equip(InventoryStore::Slot_Shirt, item, ctx);
                require(inventory.getSlot(InventoryStore::Slot_Shirt) == item
                        && item->getCellRef().getCount(false) == (i == 0 ? 1 : -1)
                        && mItems[1 - i].getCellRef().getCount(false) == otherCount
                        && mEvents == std::vector<std::string>{ "register", "remove", "equipment" },
                    "shared equip split/effect isolation mismatch");
                mEvents.clear();
                const auto restacked = inventory.unequipSlot(InventoryStore::Slot_Shirt, ctx);
                require(inventory.getSlot(InventoryStore::Slot_Shirt) == inventory.end()
                        && restacked->getCellRef().getCount(false) == (i == 0 ? 3 : -5)
                        && item->getCellRef().getCount(false) == 0
                        && mItems[1 - i].getCellRef().getCount(false) == otherCount
                        && mEvents == std::vector<std::string>{ "cleanup", "equipment" },
                    "shared unequip restack/effect isolation mismatch");
            }
        }

        PreparedPlainEquipment prepare(size_t actor, bool equip)
        {
            return PreparedPlainEquipment::prepare(
                ContainerStoreResolution(mInventories[actor], mActors[actor]->getPtr()), mItems[actor],
                mItems[actor].getCellRef().getRefNum(), mWorld.getPtrRegistryRevision(), equip,
                preparationContext(actor));
        }

        std::string luckState(size_t actor) const
        {
            if (!mNpcStats[actor])
                return {};
            std::ostringstream stream(std::ios::binary);
            ESM::ESMWriter writer;
            writer.save(stream);
            writer.startRecord("LUCK");
            ESM::ActiveSpells active;
            mNpcStats[actor]->mStats.getActiveSpells().writeState(active);
            active.save(writer);
            for (const auto& [key, value] : mNpcStats[actor]->mStats.getMagicEffects())
            {
                writer.writeHNRefId("EFID", key.mId);
                writer.writeHNRefId("ARG_", key.mArg);
                writer.writeHNT("BASE", value.getBase());
                writer.writeHNT("MODI", value.getModifier());
            }
            writer.endRecord("LUCK");
            writer.close();
            return stream.str();
        }

        struct Snapshot
        {
            struct Node
            {
                const LiveCellRefBase* mAddress;
                ReferenceLifetime::Witness mLifetime;
                std::string mCell;
                RefData mData;
                const SceneUtil::PositionAttitudeTransform* mScene;
            };
            std::array<const EquipmentNpcStats*, 2> mNpcStorage{};
            std::array<EquipmentNpcStatsValues, 2> mNpcValues;
            std::array<std::string, 2> mLuckEffects;
            PtrRegistry::Snapshot mRegistry;
            LocalScripts::List mScripts;
            std::array<std::vector<Node>, 2> mNodes;
            std::array<std::vector<ContainerStoreIterator>, 2> mSlots;
            std::array<std::tuple<float, unsigned int, bool, bool, bool, bool, bool, bool>, 2> mMetadata;
            std::vector<ContainerStoreIterator> mSelections;
            std::vector<std::string> mEvents;
            int mListenerCalls;
            std::vector<std::pair<ESM::RefNum, int>> mListenerRemovals;
            std::array<std::pair<int, size_t>, 2> mActorEffects;
            std::array<std::vector<std::pair<ESM::RefNum, int>>, 2> mRemovals;
            std::array<std::vector<ESM::RefNum>, 2> mNotifications;
            std::array<std::pair<InventoryStoreListener*, ContainerStoreListener*>, 2> mListeners;
        };

        static std::string cellBytes(const CellRef& ref)
        {
            ESM::ObjectState state;
            ref.writeState(state);
            std::ostringstream out(std::ios::binary);
            ESM::ESMWriter writer;
            writer.save(out);
            writer.startRecord(ESM::REC_CLOT);
            state.mRef.save(writer, true, true);
            writer.endRecord(ESM::REC_CLOT);
            writer.close();
            out << ref.hasChanged() << ':' << ref.getChargeIntRemainder();
            return out.str();
        }

        Snapshot snapshot() const
        {
            Snapshot result;
            result.mRegistry = mWorld.snapshotPtrRegistry();
            result.mScripts = mScripts.snapshot();
            result.mEvents = mEvents;
            result.mListenerCalls = mListener.mCalls;
            result.mListenerRemovals = mListener.mRemovals;
            for (size_t i = 0; i < 2; ++i)
            {
                const auto& store = mInventories[i];
                result.mNpcStorage[i] = mNpcStats[i].get();
                result.mLuckEffects[i] = luckState(i);
                if (mNpcStats[i])
                    result.mNpcValues[i] = mNpcStats[i]->values();
                result.mActorEffects[i] = { mActorEffects[i].mListener.mCalls, mActorEffects[i].mInventoryUpdates };
                result.mRemovals[i] = mActorEffects[i].mListener.mRemovals;
                result.mNotifications[i] = mActorEffects[i].mNotifications;
                result.mListeners[i] = { store.mInventoryListener, store.mListener };
                result.mSlots[i] = store.mSlots;
                result.mMetadata[i] = { store.mCachedWeight, store.mSeed, store.mWeightUpToDate, store.mModified,
                    store.mResolved, store.mRechargingItemsUpToDate, store.mUpdatesEnabled, store.mFirstAutoEquip };
                result.mSelections.push_back(store.mSelectedEnchantItem);
                // RefData's stock copy constructor clears activation flags.
                // Keep snapshot nodes stable instead of copying on vector growth.
                result.mNodes[i].reserve(store.mLists.mClothes.mList.size());
                for (const auto& node : store.mLists.mClothes.mList)
                    result.mNodes[i].push_back({ &node, ConstPtr(&node, nullptr).getReferenceLifetime(),
                        cellBytes(node.mRef), node.mData.copyForContainerTransfer(), node.mData.getBaseNode() });
            }
            return result;
        }

        void unchanged(const Snapshot& before) const
        {
            require(mWorld.snapshotPtrRegistry() == before.mRegistry && mScripts.snapshot() == before.mScripts
                    && mEvents == before.mEvents && mListener.mCalls == before.mListenerCalls
                    && mListener.mRemovals == before.mListenerRemovals,
                "equipment rejection/preparation changed registry, exact counters, services or live effects");
            for (size_t i = 0; i < 2; ++i)
                unchangedActor(before, i);
        }

        void unchangedActor(const Snapshot& before, size_t i) const
        {
            const auto& store = mInventories[i];
            require(before.mNpcStorage[i] == mNpcStats[i].get() && before.mLuckEffects[i] == luckState(i)
                    && (!mNpcStats[i] || before.mNpcValues[i] == mNpcStats[i]->values()),
                "Equipment rejection changed canonical NPC stats or effects");
            require(before.mActorEffects[i]
                        == std::pair{ mActorEffects[i].mListener.mCalls, mActorEffects[i].mInventoryUpdates }
                    && before.mRemovals[i] == mActorEffects[i].mListener.mRemovals
                    && before.mNotifications[i] == mActorEffects[i].mNotifications
                    && before.mListeners[i] == std::pair{ store.mInventoryListener, store.mListener },
                "equipment rejection/preparation changed actor-local effects");
            require(store.mSlots == before.mSlots[i] && store.mSelectedEnchantItem == before.mSelections[i]
                    && store.mLists.mClothes.mList.size() == before.mNodes[i].size()
                    && std::tuple{ store.mCachedWeight, store.mSeed, store.mWeightUpToDate, store.mModified,
                           store.mResolved, store.mRechargingItemsUpToDate, store.mUpdatesEnabled,
                           store.mFirstAutoEquip }
                        == before.mMetadata[i],
                "equipment rejection/preparation changed slots, selection or storage");
            size_t index = 0;
            for (const auto& node : store.mLists.mClothes.mList)
            {
                const auto& saved = before.mNodes[i][index++];
                require(&node == saved.mAddress && saved.mLifetime.isLive(&node)
                        && saved.mLifetime == ConstPtr(&node, nullptr).getReferenceLifetime()
                        && cellBytes(node.mRef) == saved.mCell
                        && node.mData.matchesContainerTransferState(saved.mData)
                        && node.mData.getBaseNode() == saved.mScene,
                    "equipment rejection/preparation changed node lifetime, values or scene binding");
            }
        }

        ESM::ObjectState seedValues(size_t actor)
        {
            ESM::ObjectState object;
            object.blank();
            mItems[actor].getCellRef().writeState(object);
            auto& ref = object.mRef;
            ref.mScale = 1.25f;
            ref.mOwner = ESM::RefId::stringRefId("shirt_owner");
            ref.mGlobalVariable = "long_equipment_global_value_for_allocation";
            ref.mSoul = ESM::RefId::stringRefId("shirt_soul");
            ref.mFaction = ESM::RefId::stringRefId("shirt_faction");
            ref.mFactionRank = 4;
            ref.mChargeInt = 17;
            ref.mChargeIntRemainder = 0.375f;
            ref.mEnchantmentCharge = 9.5f;
            ref.mTeleport = true;
            ref.mDestCell = "long_equipment_destination_for_allocation";
            ref.mLockLevel = 31;
            ref.mIsLocked = true;
            ref.mKey = ESM::RefId::stringRefId("shirt_key");
            ref.mTrap = ESM::RefId::stringRefId("shirt_trap");
            ref.mReferenceBlocked = 1;
            ref.mPos = { { 1, 2, 3 }, { 4, 5, 6 } };
            ref.mDoorDest = { { 7, 8, 9 }, { 10, 11, 12 } };
            object.mPosition = { { 13, 14, 15 }, { 16, 17, 18 } };
            object.mFlags = 7;
            object.mEnabled = actor == 0;
            object.mHasCustomState = false;
            auto& animation = object.mAnimationState.mScriptedAnims.emplace_back();
            animation.mGroup = "long_equipment_animation_for_allocation";
            animation.mTime = 2.75f;
            animation.mAbsolute = true;
            animation.mLoopCount = 0x100000002ull;
            mItems[actor].getCellRef() = CellRef(ref);
            mItems[actor].getRefData() = RefData::restore(object, {}, Compiler::Locals{});
            mItems[actor].getRefData().setBaseNode(new SceneUtil::PositionAttitudeTransform);
            return object;
        }

        // Restart scenarios use only owned saved values after the source dies.
        static PlainEquipmentValues continuationSave(size_t actor, bool equipped, bool dormantSelection)
        {
            PlainEquipmentFixture source;
            source.seedValues(actor);
            auto& inventory = source.mInventories[actor];
            auto dormant = inventory.addNewStack(source.mItems[actor], 1);
            dormant->getCellRef().unsetRefNum();
            source.mWorld.registerPtr(*dormant);
            dormant->getCellRef() = dormant->getCellRef().copyWithCount(0);
            inventory.mSelectedEnchantItem = dormantSelection ? dormant : inventory.begin();
            if (!equipped)
                inventory.equip(InventoryStore::Slot_Shirt, inventory.begin(), source.context(actor, actor));
            PlainEquipmentValues saved;
            source.prepare(actor, equipped).exportValues(source.preparationContext(actor), saved);
            saved.mLastGenerated = { 900, -1 }; // Deliberately beyond surviving IDs.
            return saved;
        }


        EquipmentCommand equipmentCommand(size_t actor, bool equip) const
        {
            return command(actor, equip);
        }

        void checkInstalledMembership(size_t actor, const PlainEquipmentValues& expected) const
        {
            require(sameValues(installedValues(actor), expected), "continuation lost exact installed values");
            for (const auto& node : mInventories[actor].mLists.mClothes.mList)
            {
                const auto ptr = mWorld.getPtr(node.mRef.getRefNum());
                require(ptr.hasLiveReference() && ptr.mRef == &node && node.mWorldModel == &mWorld
                        && ptr.mContainerStore == &mInventories[actor],
                    "continuation lost signed/active/dormant registry membership");
            }
        }

        void installContinuationFile(size_t actor, const PlainEquipmentValues& saved,
            const std::filesystem::path& path, const EquipmentBytes& expectedBytes)
        {
            const auto ids = referenceIds(saved);
            const auto e = envelope(saved.mActor);
            const EquipmentBindings bindings{ e, mStore, ids };
            const auto before = snapshot();
            const auto witnesses = restartBindings(saved.mLastGenerated);
            std::unique_ptr<const PlainEquipmentValues> output;
            EquipmentBytes bytes;
            FileFaults faults;
            require(restartEquipment(actor, mActors[actor]->getPtr(), path, bindings, witnesses, output, bytes, faults)
                        == FileReadResult::Read
                    && output && sameValues(*output, saved) && bytes == expectedBytes
                    && equipmentFileBytes(path) == expectedBytes && !mRestartActor && !mFailedClosed
                    && mWorld.getPtrRegistryRevision() == before.mRegistry.mRevision + 1
                    && mWorld.mPtrRegistry.mIndex.size() == before.mRegistry.mEntries.size() + saved.mObjects.size()
                    && mActorEffects[actor].mListener.mCalls == before.mActorEffects[actor].first
                    && mActorEffects[actor].mInventoryUpdates == before.mActorEffects[actor].second
                    && mActorEffects[actor].mListener.mRemovals == before.mRemovals[actor]
                    && mActorEffects[actor].mNotifications == before.mNotifications[actor]
                    && mScripts.snapshot() == before.mScripts && mEvents == before.mEvents,
                "continuation restart changed file/counters or replayed effects");
            checkInstalledMembership(actor, saved);
            unchangedActor(before, 1 - actor);
            for (const auto& [id, binding] : before.mRegistry.mEntries)
                require(mWorld.snapshotPtrRegistry().mEntries.at(id) == binding,
                    "continuation restart changed retained registry mapping");
        }

        EquipmentBytes startContinuation(size_t actor, const PlainEquipmentValues& saved,
            const std::filesystem::path& path)
        {
            seedValues(1 - actor);
            EquipmentBytes bytes;
            {
                EquipmentFileSink initial(path);
                const auto ids = referenceIds(saved);
                const auto e = envelope(saved.mActor);
                FileFaults faults;
                require(initial.write(saved, { e, mStore, ids }, bytes, faults) == TestPersistenceResult::Accepted,
                    "continuation initial file setup failed");
            } // Every post-restart command uses another sink.
            installContinuationFile(actor, saved, path, bytes);
            return bytes;
        }

        PreparedPlainEquipment prepareContinuation(size_t actor, bool equip)
        {
            // Resolve a current member for each new operation. A restacked shirt
            // remains a registered dormant node, not a valid new equip request.
            auto& inventory = mInventories[actor];
            const auto item = equip ? inventory.begin() : inventory.mSlots[InventoryStore::Slot_Shirt];
            require(item != inventory.end(), "continuation requires a current active shirt");
            mItems[actor] = *item;
            return prepare(actor, equip);
        }

        void commitContinuation(size_t actor, bool equip, EquipmentFileSink& file,
            const std::filesystem::path& path, std::unique_ptr<const PlainEquipmentResult>& output,
            EquipmentBytes& bytes, size_t failAt = 0, std::unique_ptr<const EquipmentSuccess>* commandOutput = nullptr)
        {
            const auto anchor = mItems[actor];
            auto prepared = prepareContinuation(actor, equip);
            const auto oldItem = mItems[actor];
            // The command must resolve its own item even after this fixture's
            // retained anchor became dormant in a prior restack.
            if (commandOutput)
                mItems[actor] = anchor;
            const auto before = snapshot();
            const auto prior = installedValues(actor);
            const auto identity = oldItem.getCellRef().getRefNum();
            const auto count = oldItem.getCellRef().getCount(false);
            // An independent expected ledger for these homogeneous shirt cases;
            // this is not a second general equipment implementation.
            PlainEquipmentResult expected{ prior.mActor, equip ? identity : ESM::RefNum{}, prior.mSelected,
                prior.mLastGenerated, {}, {} };
            for (const auto& object : prior.mObjects)
                expected.mItems.push_back({ object.mRef.mRefNum, object.mRef.mRefID, object.mRef.mCount });
            auto original = std::find_if(expected.mItems.begin(), expected.mItems.end(),
                [&](const auto& item) { return item.mIdentity == identity; });
            using Kind = PlainEquipmentResult::EffectKind;
            size_t splits = 0, updates = 0;
            auto removals = before.mRemovals[actor];
            auto notifications = before.mNotifications[actor];
            int calls = 1;
            if (equip && std::abs(count) > 1)
            {
                splits = 1;
                updates = 2;
                calls = 2;
                if (++expected.mLastGenerated.mIndex == 0)
                    --expected.mLastGenerated.mContentFile;
                const int sign = count > 0 ? 1 : -1;
                original->mCount = sign;
                expected.mItems.push_back({ expected.mLastGenerated, original->mBase, count - sign });
                expected.mEffects = { { Kind::RegisterSplit, prior.mActor, expected.mLastGenerated, 0 },
                    { Kind::InventoryUpdated, prior.mActor, {}, 0 },
                    { Kind::ItemRemoved, prior.mActor, identity, std::abs(count) - 1 },
                    { Kind::InventoryUpdated, prior.mActor, {}, 0 } };
                removals.emplace_back(identity, std::abs(count) - 1);
                notifications.insert(notifications.end(), 2, prior.mActor);
            }
            else if (!equip)
            {
                auto remainder = std::find_if(expected.mItems.begin(), expected.mItems.end(),
                    [&](const auto& item) { return item.mIdentity != identity && item.mCount != 0; });
                if (remainder != expected.mItems.end())
                {
                    remainder->mCount += count;
                    original->mCount = 0;
                    expected.mEffects.push_back({ Kind::DeleteStackScript, prior.mActor, identity, 0 });
                }
                if (expected.mSelected == identity)
                    expected.mSelected = {};
            }
            expected.mEffects.push_back({ Kind::EquipmentChanged, prior.mActor, {}, 0 });
            require(prepared.result() == expected, "continuation differs from exact shirt transition/effect ledger");
            PlainEquipmentValues saved;
            prepared.exportValues(preparationContext(actor), saved);
            const auto ids = referenceIds(saved);
            const auto e = envelope(saved.mActor);
            const EquipmentBindings bindings{ e, mStore, ids };
            FileFaults faults{ FileFault::None, 17 };
            Allocations::Trace trace;
            TestPersistenceResult outcome;
            const auto command = equipmentCommand(actor, equip);
            {
                Allocations::Observe observe(trace, failAt);
                if (commandOutput)
                    outcome = executeEquipment(*this, { command.mActor }, command, file, bindings, *commandOutput, bytes, faults);
                else
                    outcome = commitEquipment(actor, mActors[actor]->getPtr(), std::move(prepared),
                        file, bindings, output, bytes, faults);
            }
            PlainEquipmentValues decoded;
            decodeEquipment(equipmentFileBytes(path), bindings, decoded);
            const EquipmentSuccess expectedSuccess{ command, ownedId(expected.mSlots[InventoryStore::Slot_Shirt]), ownedId(expected.mSelected),
                ownedId(expected.mLastGenerated), static_cast<size_t>(before.mRegistry.mRevision + splits) };
            require(outcome == TestPersistenceResult::Accepted
                    && (commandOutput ? *commandOutput && **commandOutput == expectedSuccess : output && *output == expected)
                    && sameValues(saved, decoded) && bytes == equipmentFileBytes(path) && !oldItem.hasLiveReference()
                    && mWorld.getLastGeneratedRefNum() == expected.mLastGenerated
                    && mWorld.getPtrRegistryRevision() == before.mRegistry.mRevision + splits
                    && mWorld.mPtrRegistry.mIndex.size() == before.mRegistry.mEntries.size() + splits
                    && mActorEffects[actor].mListener.mCalls == before.mActorEffects[actor].first + calls
                    && mActorEffects[actor].mInventoryUpdates == before.mActorEffects[actor].second + updates
                    && mActorEffects[actor].mListener.mRemovals == removals
                    && mActorEffects[actor].mNotifications == notifications
                    && mScripts.snapshot() == before.mScripts && mEvents == before.mEvents
                    && trace.allocations(Allocations::Phase::Installation) == 0
                    && trace.allocations(Allocations::Phase::Publication) == 0
                    && trace.allocations(Allocations::Phase::Retirement) == 0
                    && (failAt == 0 || (trace.mFailures == 0 && trace.mTotal + 1 == failAt))
                    && trace.mTrackingOverflow == 0,
                "continuation lost durable values/counters or emitted effects beyond the new commit");
            checkInstalledMembership(actor, saved);
            unchangedActor(before, 1 - actor);
            for (const auto& [id, binding] : before.mRegistry.mEntries)
                if (binding.getContainer() != &mInventories[actor])
                    require(mWorld.snapshotPtrRegistry().mEntries.at(id) == binding,
                        "continuation changed unrelated actor registry mapping");
        }

        static void checkCommandGuards(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            enum class Guard
            {
                Caller, EmptyCaller, EmptyActor, EmptyItem, MissingActor, MissingItem, OtherActor, OtherItem,
                ActorAsItem, ItemAsActor, OldRevision, FutureRevision, EmptyRevision, DormantItem, InvalidState,
                WrongState, MissingActorMapping, MissingItemMapping, WrongActorMapping, WrongItemMapping,
                ExpiredItem, ActorBinding, RuntimeBinding, ContentBinding
            };
            size_t rejected = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                    for (auto guard : { Guard::Caller, Guard::EmptyCaller, Guard::EmptyActor, Guard::EmptyItem,
                             Guard::MissingActor, Guard::MissingItem, Guard::OtherActor, Guard::OtherItem,
                             Guard::ActorAsItem, Guard::ItemAsActor, Guard::OldRevision, Guard::FutureRevision,
                             Guard::EmptyRevision, Guard::DormantItem, Guard::InvalidState, Guard::WrongState,
                             Guard::MissingActorMapping, Guard::MissingItemMapping, Guard::WrongActorMapping,
                             Guard::WrongItemMapping, Guard::ExpiredItem, Guard::ActorBinding,
                             Guard::RuntimeBinding, Guard::ContentBinding })
                    {
                        PlainEquipmentFixture f;
                        for (size_t i = 0; i < 2; ++i)
                            f.seedValues(i);
                        auto& inventory = f.mInventories[actor];
                        auto dormant = inventory.addNewStack(f.mItems[actor], 1);
                        dormant->getCellRef().unsetRefNum();
                        f.mWorld.registerPtr(*dormant);
                        dormant->getCellRef() = dormant->getCellRef().copyWithCount(0);
                        if (!equip)
                            inventory.equip(InventoryStore::Slot_Shirt, inventory.begin(), f.context(actor, actor));
                        f.bindEffects(0);
                        f.bindEffects(1);
                        // Fixture-owned lazy service witness is setup storage,
                        // not a retained allocation from the rejected command.
                        f.mScripts.lifetimeWitness();
                        const auto path = scratch / "guard.bin";
                        const auto otherPath = scratch / "guard-other.bin";
                        EquipmentBytes priorBytes, otherBytes;
                        for (size_t i : { actor, 1 - actor })
                        {
                            const auto saved = f.installedValues(i);
                            const auto ids = referenceIds(saved);
                            const auto e = envelope(saved.mActor);
                            EquipmentFileSink initial(i == actor ? path : otherPath);
                            FileFaults faults;
                            require(initial.write(saved, { e, f.mStore, ids }, i == actor ? priorBytes : otherBytes, faults)
                                    == TestPersistenceResult::Accepted,
                                "equipment command guard file setup failed");
                        }
                        const auto values = f.installedValues(actor);
                        const auto ids = referenceIds(values);
                        auto e = envelope(values.mActor);
                        auto command = f.equipmentCommand(actor, equip);
                        const auto original = command;
                        EquipmentCaller caller{ command.mActor };
                        const auto other = ownedId(f.mActors[1 - actor]->getPtr().getCellRef().getRefNum());
                        const auto itemId = f.mItems[actor].getCellRef().getRefNum();
                        switch (guard)
                        {
                            case Guard::Caller: caller.mActor = other; break;
                            case Guard::EmptyCaller: caller.mActor = {}; break;
                            case Guard::EmptyActor: command.mActor = caller.mActor = {}; break;
                            case Guard::EmptyItem: command.mItem = {}; break;
                            case Guard::MissingActor: command.mActor = caller.mActor = { 123456, -1 }; break;
                            case Guard::MissingItem: command.mItem = { 123456, -1 }; break;
                            case Guard::OtherActor: command.mActor = caller.mActor = other; break;
                            case Guard::OtherItem: command.mItem = ownedId(f.mItems[1 - actor].getCellRef().getRefNum()); break;
                            case Guard::ActorAsItem: command.mItem = command.mActor; break;
                            case Guard::ItemAsActor: command.mActor = caller.mActor = command.mItem; break;
                            case Guard::OldRevision: --command.mExpectedRevision; break;
                            case Guard::FutureRevision: ++command.mExpectedRevision; break;
                            case Guard::EmptyRevision: command.mExpectedRevision = 0; break;
                            case Guard::DormantItem: command.mItem = ownedId(dormant->getCellRef().getRefNum()); break;
                            case Guard::InvalidState: command.mState = static_cast<EquipmentRequestedState>(255); break;
                            case Guard::WrongState:
                                command.mState = equip ? EquipmentRequestedState::Unequipped : EquipmentRequestedState::Equipped;
                                break;
                            case Guard::MissingActorMapping: f.mWorld.mPtrRegistry.mIndex.erase(values.mActor); break;
                            case Guard::MissingItemMapping: f.mWorld.mPtrRegistry.mIndex.erase(itemId); break;
                            case Guard::WrongActorMapping:
                                f.mWorld.mPtrRegistry.mIndex.at(values.mActor) = f.mActors[1 - actor]->getPtr();
                                break;
                            case Guard::WrongItemMapping:
                                f.mWorld.mPtrRegistry.mIndex.at(itemId) = *dormant;
                                break;
                            case Guard::ExpiredItem:
                                // Retain an expired registry witness; never dereference it in command resolution.
                                inventory.mLists.mClothes.mList.front().mWorldModel = nullptr;
                                inventory.mLists.mClothes.mList.pop_front();
                                inventory.mSlots[InventoryStore::Slot_Shirt] = inventory.end();
                                break;
                            case Guard::ActorBinding: e.mActor = f.mActors[1 - actor]->getPtr().getCellRef().getRefNum(); break;
                            case Guard::RuntimeBinding: e.mRuntime += "-wrong"; break;
                            case Guard::ContentBinding: e.mContent[0] ^= 1; break;
                        }
                        auto output = std::make_unique<const EquipmentSuccess>(EquipmentSuccess{ original, {}, {}, {}, 999 });
                        const auto* outputStorage = output.get();
                        const auto outputValue = *output;
                        auto bytes = priorBytes;
                        const auto* byteStorage = bytes.data();
                        const auto before = f.snapshot();
                        const auto anchors = f.mItems;
                        EquipmentFileSink file(path);
                        FileFaults faults;
                        Allocations::Trace trace;
                        bool caught = false;
                        {
                            Allocations::Observe observe(trace);
                            try
                            {
                                executeEquipment(f, caller, command, file, { e, f.mStore, ids }, output, bytes, faults);
                            }
                            catch (const std::invalid_argument& error)
                            {
                                caught = !std::string_view(error.what()).empty();
                            }
                        }
                        if (!caught || trace.visits(Allocations::Phase::Persistence) != 0 || trace.mOutstanding != 0)
                            std::cerr << "command guard actor=" << actor << " equip=" << equip
                                      << " case=" << static_cast<int>(guard) << " caught=" << caught
                                      << " persistence=" << trace.visits(Allocations::Phase::Persistence)
                                      << " outstanding=" << trace.mOutstanding << '\n';
                        require(caught && output.get() == outputStorage && *output == outputValue
                                && bytes.data() == byteStorage && bytes == priorBytes
                                && equipmentFileBytes(path) == priorBytes && equipmentFileBytes(otherPath) == otherBytes
                                && !std::filesystem::exists(std::filesystem::path(path).concat(".tmp"))
                                && !std::filesystem::exists(std::filesystem::path(otherPath).concat(".tmp"))
                                && faults.mWrites == 0 && !file.failedClosed() && !f.mFailedClosed
                                && trace.visits(Allocations::Phase::Persistence) == 0
                                && trace.visits(Allocations::Phase::Installation) == 0
                                && trace.visits(Allocations::Phase::Publication) == 0
                                && trace.mOutstanding == 0 && trace.mTrackingOverflow == 0
                                && sameReference(f.mItems[0], anchors[0]) && sameReference(f.mItems[1], anchors[1]),
                            "equipment command rejection changed state, publication, files or effects");
                        f.unchanged(before);
                        ++rejected;
                    }
            std::cout << "equipment owned command caller/identity/revision/state/binding rejections=" << rejected << '\n';
        }

        static void checkCommand(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            std::unique_ptr<const EquipmentSuccess> success;
            EquipmentBytes bytes;
            size_t commits = 0;
            {
                PlainEquipmentFixture f;
                for (size_t actor = 0; actor < 2; ++actor)
                {
                    f.seedValues(actor);
                    f.bindEffects(actor);
                }
                std::unique_ptr<const PlainEquipmentResult> internal;
                for (size_t actor = 0; actor < 2; ++actor)
                {
                    const auto path = scratch / (actor == 0 ? "first.bin" : "second.bin");
                    EquipmentFileSink file(path);
                    for (bool equip : { true, false, true, false })
                    {
                        f.commitContinuation(actor, equip, file, path, internal, bytes, 0, &success);
                        ++commits;
                    }
                }
            }
            require(success && success->mCommand.mActor.mIndex != 0 && !bytes.empty(),
                "equipment command publication borrowed a destroyed fixture");
            std::cout << "equipment owned command isolated commits=" << commits << '\n';
        }

        static void checkRestartContinuation(const std::filesystem::path& scratch, bool commands = false)
        {
            EquipmentScratch directory(scratch);
            size_t commits = 0;
            std::unique_ptr<const PlainEquipmentResult> output;
            std::unique_ptr<const EquipmentSuccess> success;
            EquipmentBytes bytes;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equipped : { false, true })
                    for (bool dormant : { false, true })
                    {
                        auto saved = continuationSave(actor, equipped, dormant);
                        if (dormant)
                            saved.mLastGenerated = { std::numeric_limits<uint32_t>::max(), -2 };
                        PlainEquipmentFixture f(actor);
                        if (dormant)
                            f.mWorld.mPtrRegistry.mRevision = std::numeric_limits<size_t>::max() - 1;
                        const auto path = scratch / "continued.bin";
                        f.startContinuation(actor, saved, path);
                        EquipmentFileSink file(path);
                        for (bool equip : { !equipped, equipped, !equipped })
                        {
                            f.commitContinuation(actor, equip, file, path, output, bytes, 0, commands ? &success : nullptr);
                            ++commits;
                        }
                        // The same fixture can operate on its other actor; that
                        // actor's file is independent, not a two-player world save.
                        const auto otherPath = scratch / "other.bin";
                        EquipmentFileSink otherFile(otherPath);
                        const auto actorFile = equipmentFileBytes(path);
                        for (bool equip : { true, false })
                        {
                            f.commitContinuation(1 - actor, equip, otherFile, otherPath, output, bytes, 0, commands ? &success : nullptr);
                            require(equipmentFileBytes(path) == actorFile, "other actor overwrote restored actor file");
                            ++commits;
                        }
                    }
            require((commands ? success && success->mCommand.mActor.mIndex != 0 : output && !output->mItems.empty())
                    && !bytes.empty(), "continuation publication borrowed fixture");
            std::cout << "equipment post-restart isolated commits=" << commits << '\n';
        }

        size_t continuationAllocations(size_t actor, bool equip, const std::filesystem::path& path,
            const std::filesystem::path& otherPath, bool commands = false)
        {
            using namespace Allocations;
            auto proposal = prepareContinuation(actor, equip);
            const auto expected = proposal.result();
            const auto* proposalStorage = &proposal.result();
            PlainEquipmentValues saved;
            proposal.exportValues(preparationContext(actor), saved);
            const auto ids = referenceIds(saved);
            const auto e = envelope(saved.mActor);
            const EquipmentBindings bindings{ e, mStore, ids };
            EquipmentBytes priorBytes;
            FileFaults faults;
            {
                EquipmentFileSink initial(path);
                require(initial.write(installedValues(actor), bindings, priorBytes, faults)
                        == TestPersistenceResult::Accepted,
                    "continuation allocation prior file setup failed");
            }
            const auto otherBytes = equipmentFileBytes(otherPath);
            auto output = std::make_unique<const PlainEquipmentResult>(expected);
            const auto* outputStorage = output.get();
            const auto command = equipmentCommand(actor, equip);
            auto success = std::make_unique<const EquipmentSuccess>(EquipmentSuccess{ command, {}, {}, {}, 999 });
            const auto* successStorage = success.get();
            const auto successValue = *success;
            EquipmentBytes bytes{ 'o', 'l', 'd' };
            const auto bytesValue = bytes;
            const auto* bytesStorage = bytes.data();
            const auto before = snapshot();
            const auto unchangedOutput = [&] {
                unchanged(before);
                require(&proposal.result() == proposalStorage && proposal.result() == expected
                        && output.get() == outputStorage && *output == expected
                        && success.get() == successStorage && *success == successValue
                        && bytes.data() == bytesStorage && bytes == bytesValue
                        && equipmentFileBytes(path) == priorBytes && equipmentFileBytes(otherPath) == otherBytes
                        && !std::filesystem::exists(std::filesystem::path(path).concat(".tmp"))
                        && !mFailedClosed,
                    "continuation allocation changed state, output storage/value or actor files");
            };
            // Count a discarded preparation, then assign into an existing owned
            // proposal under every failure. No failed assignment may consume it.
            Trace preparation;
            {
                Observe observe(preparation);
                InPhase phase(Phase::Preparation);
                prepareContinuation(actor, equip);
            }
            require(preparation.mTotal > 0 && preparation.mOutstanding == 0 && preparation.mTrackingOverflow == 0,
                "continuation preparation allocation baseline leaked");
            unchangedOutput();
            size_t failures = 0;
            // Command sweeps below already include preparation in every attempt.
            for (size_t fail = 1; !commands && fail <= preparation.mTotal; ++fail)
            {
                Trace trace;
                bool rejected = false;
                {
                    Observe observe(trace, fail);
                    InPhase phase(Phase::Preparation);
                    try
                    {
                        proposal = prepareContinuation(actor, equip);
                    }
                    catch (const std::exception&)
                    {
                        rejected = true;
                    }
                }
                require(rejected && trace.mFailures == 1 && trace.mOutstanding == 0 && trace.mTrackingOverflow == 0,
                    "continuation preparation allocation escaped rejection or leaked");
                unchangedOutput();
                ++failures;
            }
            proposal.validate(preparationContext(actor));
            require(prepareContinuation(actor, equip).result() == expected,
                "continuation preparation retry changed proposal");

            // A creation fault counts the full fallible commit path without
            // installing it. Every attempt uses a sink constructed after restart.
            const auto attempt = [&](Trace& trace, size_t fail, FileFault fault) {
                EquipmentFileSink fresh(path);
                auto prepared = prepareContinuation(actor, equip);
                faults = { fault, 17 };
                TestPersistenceResult outcome = TestPersistenceResult::Rejected;
                bool rejected = false;
                {
                    Observe observe(trace, fail);
                    try
                    {
                        outcome = commands
                            ? executeEquipment(*this, { command.mActor }, command, fresh, bindings, success, bytes, faults)
                            : commitEquipment(actor, mActors[actor]->getPtr(), std::move(prepared),
                                fresh, bindings, output, bytes, faults);
                    }
                    catch (const std::exception&)
                    {
                        rejected = true;
                    }
                }
                require(!fresh.failedClosed() && outcome == TestPersistenceResult::Rejected
                        && rejected == (fail != 0) && trace.mFailures == (fail != 0 ? 1 : 0)
                        && trace.mOutstanding == 0 && trace.mTrackingOverflow == 0
                        && trace.visits(Phase::Installation) == 0 && trace.visits(Phase::Publication) == 0
                        && faults.mWrites == 0,
                    "continuation commit allocation escaped rejection, installed or leaked");
                unchangedOutput();
            };
            Trace count;
            attempt(count, 0, FileFault::Create);
            require(count.mTotal > 0 && count.allocations(Phase::Persistence) > 0,
                "continuation commit allocation baseline missed persistence staging");
            for (size_t fail = 1; fail <= count.mTotal; ++fail)
            {
                Trace trace;
                attempt(trace, fail, FileFault::None);
                ++failures;
            }
            EquipmentFileSink retry(path);
            // The ledger verifies this retry's complete values and only its new
            // effects. Arming the next allocation also covers the accepted tail.
            commitContinuation(actor, equip, retry, path, output, bytes, count.mTotal + 1, commands ? &success : nullptr);
            require(equipmentFileBytes(otherPath) == otherBytes,
                "continuation allocation retry changed the other actor file");
            return failures;
        }

        static void checkRestartContinuationAllocations(const std::filesystem::path& scratch, bool commands = false)
        {
            EquipmentScratch directory(scratch);
            size_t failures = 0, retries = 0;
            for (size_t restoredActor = 0; restoredActor < 2; ++restoredActor)
                for (size_t actor = 0; actor < 2; ++actor)
                    for (bool equip : { true, false })
                    {
                        PlainEquipmentFixture f(restoredActor);
                        const auto restoredPath = scratch / "restored.bin";
                        const auto otherPath = scratch / "other.bin";
                        f.startContinuation(restoredActor, continuationSave(restoredActor, false, true), restoredPath);
                        {
                            const auto other = f.installedValues(1 - restoredActor);
                            const auto ids = referenceIds(other);
                            const auto e = envelope(other.mActor);
                            EquipmentFileSink initial(otherPath);
                            EquipmentBytes bytes;
                            FileFaults faults;
                            require(initial.write(other, { e, f.mStore, ids }, bytes, faults)
                                    == TestPersistenceResult::Accepted,
                                "continuation allocation other actor file setup failed");
                        }
                        const auto& path = actor == restoredActor ? restoredPath : otherPath;
                        if (!equip)
                        {
                            EquipmentFileSink initial(path);
                            std::unique_ptr<const PlainEquipmentResult> output;
                            std::unique_ptr<const EquipmentSuccess> success;
                            EquipmentBytes bytes;
                            f.commitContinuation(actor, true, initial, path, output, bytes, 0, commands ? &success : nullptr);
                        }
                        failures += f.continuationAllocations(actor, equip, path,
                            actor == restoredActor ? otherPath : restoredPath, commands);
                        ++retries;
                    }
            std::cout << "equipment post-restart allocation failures=" << failures
                      << " remaining-after-failure=0 verified retries=" << retries << '\n';
        }

        static void checkRestartContinuationGuards(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            size_t rejected = 0;
            for (size_t restoredActor = 0; restoredActor < 2; ++restoredActor)
                for (size_t actor = 0; actor < 2; ++actor)
                    for (int test = 0; test < 16; ++test)
                    {
                        PlainEquipmentFixture f(restoredActor);
                        f.startContinuation(restoredActor, continuationSave(restoredActor, false, true),
                            scratch / "restart.bin");
                        auto prepared = f.prepareContinuation(actor, true);
                        const auto prior = f.installedValues(actor);
                        const auto ids = referenceIds(prior);
                        auto e = envelope(prior.mActor);
                        ESMStore foreign;
                        const ESMStore* content = &f.mStore;
                        auto caller = f.mActors[actor]->getPtr();
                        auto& inventory = f.mInventories[actor];
                        const auto oldStorage = inventory.mStorageIdentity;
                        const auto oldSelection = inventory.mSelectedEnchantItem;
                        const auto oldCount = f.mItems[actor].getCellRef().getCount(false);
                        const auto path = scratch / "guard.bin";
                        EquipmentFileSink file(path);
                        EquipmentBytes bytes;
                        FileFaults faults;
                        require(file.write(prior, { e, f.mStore, ids }, bytes, faults) == TestPersistenceResult::Accepted,
                            "post-restart guard file setup failed");
                        auto output = std::make_unique<const PlainEquipmentResult>(prepared.result());
                        std::optional<InventoryStore> alternate;
                        switch (test)
                        {
                            case 0: caller = f.mActors[1 - actor]->getPtr(); break;
                            case 1: caller.mContainerStore = &inventory; break;
                            case 2:
                            {
                                ManualRef dead(f.mStore, ESM::RefId::stringRefId("equipment_actor"));
                                dead.getPtr().getCellRef().setRefNum(prior.mActor);
                                caller = dead.getPtr();
                                break;
                            }
                            case 3: e.mRuntime += "-foreign"; break;
                            case 4: e.mContent[0] ^= 1; break;
                            case 5: e.mActor = f.mActors[1 - actor]->getPtr().getCellRef().getRefNum(); break;
                            case 6: content = &foreign; break;
                            case 7:
                            {
                                // Same desired operation is possible again, but
                                // the old nodes/preparation no longer authorize it.
                                f.commitContinuation(actor, true, file, path, output, bytes);
                                f.commitContinuation(actor, false, file, path, output, bytes);
                                break;
                            }
                            case 8:
                            {
                                const auto otherPath = scratch / "other.bin";
                                EquipmentFileSink other(otherPath);
                                f.commitContinuation(1 - actor, true, other, otherPath, output, bytes);
                                break;
                            }
                            case 9:
                                std::destroy_at(&f.mScripts);
                                std::construct_at(&f.mScripts, f.mStore);
                                break;
                            case 10:
                            case 11:
                            {
                                alternate.emplace();
                                alternate->setPtr(caller, f.mWorld);
                                Misc::Rng::Generator rng{ 0 };
                                alternate->fill({}, {}, rng);
                                auto item = *alternate->addNewStack(f.mItems[actor], 2);
                                item.getCellRef().unsetRefNum();
                                f.mWorld.registerPtr(item);
                                prepared = PreparedPlainEquipment::prepare(ContainerStoreResolution(*alternate, caller),
                                    item, item.getCellRef().getRefNum(), f.mWorld.getPtrRegistryRevision(), true,
                                    f.preparationContext(actor));
                                if (test == 11)
                                {
                                    alternate.reset();
                                    alternate.emplace(); // Same address, expired lifetime.
                                }
                                break;
                            }
                            case 12: inventory.setInvListener(&f.mListener); break;
                            case 13: f.mItems[actor].getCellRef().setCount(2); break;
                            case 14: inventory.mSelectedEnchantItem = inventory.begin(); break;
                            case 15: inventory.mStorageIdentity = f.mInventories[1 - actor].mStorageIdentity; break;
                        }
                        const auto before = f.snapshot();
                        const auto priorBytes = equipmentFileBytes(path);
                        const auto* outputStorage = output.get();
                        const auto outputValue = *output;
                        const auto* byteStorage = bytes.data();
                        const auto byteValue = bytes;
                        faults = {};
                        Allocations::Trace trace;
                        bool failed = false;
                        {
                            Allocations::Observe observe(trace);
                            try
                            {
                                f.commitEquipment(actor, caller, std::move(prepared), file,
                                    { e, *content, ids }, output, bytes, faults);
                            }
                            catch (const std::invalid_argument& error)
                            {
                                failed = !std::string_view(error.what()).empty();
                            }
                        }
                        if (!failed)
                            std::cerr << "post-restart guard restored=" << restoredActor << " actor=" << actor
                                      << " case=" << test << '\n';
                        require(failed && output.get() == outputStorage && *output == outputValue
                                && bytes.data() == byteStorage && bytes == byteValue && equipmentFileBytes(path) == priorBytes
                                && faults.mWrites == 0 && trace.visits(Allocations::Phase::Persistence) == 0
                                && trace.visits(Allocations::Phase::Installation) == 0
                                && trace.visits(Allocations::Phase::Publication) == 0 && !file.failedClosed() && !f.mFailedClosed,
                            "post-restart guard changed state/output/file or poisoned safe retry");
                        f.unchanged(before);
                        // Restore intentional test mutations; expired services,
                        // nodes and preparations are replaced by current ones.
                        alternate.reset();
                        if (test == 12)
                            f.bindEffects(actor);
                        if (test == 13)
                            f.mItems[actor].getCellRef().setCount(oldCount);
                        if (test == 14)
                            inventory.mSelectedEnchantItem = oldSelection;
                        if (test == 15)
                            inventory.mStorageIdentity = oldStorage;
                        f.commitContinuation(actor, true, file, path, output, bytes);
                        ++rejected;
                    }
            std::cout << "equipment post-restart stale/caller/binding/lifetime rejections and retries=" << rejected << '\n';
        }

        static void checkRestartContinuationPersistence(const std::filesystem::path& scratch, bool commands = false)
        {
            EquipmentScratch directory(scratch);
            size_t safe = 0, uncertain = 0, blocked = 0;
            for (size_t restoredActor = 0; restoredActor < 2; ++restoredActor)
                for (size_t actor = 0; actor < 2; ++actor)
                    for (bool equip : { true, false })
                        for (auto failure : { FileFault::Create, FileFault::Write, FileFault::Flush, FileFault::Close,
                                 FileFault::Replace, FileFault::ReplaceError, FileFault::AfterReplace, FileFault::Barrier,
                                 FileFault::ReadOpen, FileFault::ReadSize, FileFault::Read, FileFault::ReadEof, FileFault::ReadClose })
                        {
                            PlainEquipmentFixture f(restoredActor);
                            f.startContinuation(restoredActor, continuationSave(restoredActor, false, true),
                                scratch / "restart.bin");
                            const auto path = scratch / "persistence.bin";
                            const auto otherPath = scratch / "persistence-other.bin";
                            EquipmentBytes otherBytes;
                            {
                                const auto otherValues = f.installedValues(1 - actor);
                                const auto otherIds = referenceIds(otherValues);
                                const auto otherEnvelope = envelope(otherValues.mActor);
                                EquipmentFileSink initial(otherPath);
                                FileFaults faults;
                                require(initial.write(otherValues, { otherEnvelope, f.mStore, otherIds }, otherBytes, faults)
                                        == TestPersistenceResult::Accepted,
                                    "post-restart persistence other actor file setup failed");
                            }
                            EquipmentFileSink file(path);
                            EquipmentBytes bytes;
                            std::unique_ptr<const PlainEquipmentResult> output;
                            std::unique_ptr<const EquipmentSuccess> success;
                            if (!equip)
                                f.commitContinuation(actor, true, file, path, output, bytes, 0, commands ? &success : nullptr);
                            auto prepared = f.prepareContinuation(actor, equip);
                            PlainEquipmentValues saved;
                            prepared.exportValues(f.preparationContext(actor), saved);
                            const auto prior = f.installedValues(actor);
                            const auto ids = referenceIds(saved);
                            const auto e = envelope(prior.mActor);
                            const EquipmentBindings bindings{ e, f.mStore, ids };
                            FileFaults faults;
                            EquipmentBytes priorBytes, newBytes;
                            require(file.write(prior, bindings, priorBytes, faults) == TestPersistenceResult::Accepted,
                                "post-restart persistence prior file setup failed");
                            encodeEquipment(saved, bindings, newBytes);
                            require(priorBytes != newBytes, "post-restart persistence requires distinct files");
                            if (!output)
                                output = std::make_unique<const PlainEquipmentResult>(prepared.result());
                            if (!success)
                                success = std::make_unique<const EquipmentSuccess>();
                            const auto* successStorage = success.get();
                            const auto successValue = *success;
                            const auto command = f.equipmentCommand(actor, equip);
                            bytes = priorBytes;
                            const auto* outputStorage = output.get();
                            const auto outputValue = *output;
                            const auto* byteStorage = bytes.data();
                            const auto before = f.snapshot();
                            faults = { failure, 17 };
                            Allocations::Trace trace;
                            TestPersistenceResult outcome;
                            {
                                Allocations::Observe observe(trace);
                                outcome = commands
                                    ? executeEquipment(f, { command.mActor }, command, file, bindings, success, bytes, faults)
                                    : f.commitEquipment(actor, f.mActors[actor]->getPtr(), std::move(prepared),
                                        file, bindings, output, bytes, faults);
                            }
                            const bool poisoned = failure >= FileFault::ReplaceError;
                            const auto actual = equipmentFileBytes(path);
                            const auto unchanged = [&] {
                                f.unchanged(before);
                                require(output.get() == outputStorage && *output == outputValue
                                        && success.get() == successStorage && *success == successValue
                                        && bytes.data() == byteStorage && bytes == priorBytes && equipmentFileBytes(path) == actual
                                        && equipmentFileBytes(otherPath) == otherBytes
                                        && !std::filesystem::exists(std::filesystem::path(otherPath).concat(".tmp")),
                                    "post-restart failed commit changed prior publication/file");
                            };
                            require(outcome == (poisoned ? TestPersistenceResult::Uncertain : TestPersistenceResult::Rejected)
                                    && f.mFailedClosed == poisoned && file.failedClosed() == poisoned
                                    && faults.mReached == (failure == FileFault::Replace ? FileFault::Close
                                        : failure == FileFault::ReplaceError || failure == FileFault::AfterReplace
                                            ? FileFault::Replace : failure >= FileFault::ReadOpen ? FileFault::Read : failure)
                                    && trace.visits(Allocations::Phase::Installation) == 0
                                    && trace.visits(Allocations::Phase::Publication) == 0
                                    && trace.mOutstanding == 0 && trace.mTrackingOverflow == 0
                                    && actual == (failure > FileFault::ReplaceError ? newBytes : priorBytes)
                                    && !std::filesystem::exists(std::filesystem::path(path).concat(".tmp")),
                                "post-restart persistence failure installed effects or left incomplete file");
                            unchanged();
                            if (!poisoned)
                            {
                                f.commitContinuation(actor, equip, file, path, output, bytes, 0, commands ? &success : nullptr);
                                require(sameValues(f.installedValues(actor), saved) && equipmentFileBytes(otherPath) == otherBytes,
                                    "safe retry changed intended values or other actor file");
                                ++safe;
                                continue;
                            }
                            for (size_t retryActor = 0; retryActor < 2; ++retryActor)
                                for (bool freshSink : { false, true })
                                {
                                    const bool retryEquip = !f.installedValues(retryActor).mSlots[InventoryStore::Slot_Shirt].isSet();
                                    auto retry = f.prepareContinuation(retryActor, retryEquip);
                                    const auto retryValues = f.installedValues(retryActor);
                                    const auto retryIds = referenceIds(retryValues);
                                    const auto retryEnvelope = envelope(retryValues.mActor);
                                    const auto retryCommand = f.equipmentCommand(retryActor, retryEquip);
                                    const auto retryPath = scratch / "fresh-sink.bin";
                                    EquipmentFileSink fresh(retryPath);
                                    faults = {};
                                    Allocations::Trace retryTrace;
                                    {
                                        Allocations::Observe observe(retryTrace, 1);
                                        outcome = commands
                                            ? executeEquipment(f, { retryCommand.mActor }, retryCommand, freshSink ? fresh : file,
                                                { retryEnvelope, f.mStore, retryIds }, success, bytes, faults)
                                            : f.commitEquipment(retryActor, f.mActors[retryActor]->getPtr(), std::move(retry),
                                                freshSink ? fresh : file, { retryEnvelope, f.mStore, retryIds }, output, bytes, faults);
                                    }
                                    require(outcome == TestPersistenceResult::Uncertain && retryTrace.mTotal == 0
                                            && faults.mWrites == 0 && !std::filesystem::exists(retryPath),
                                        "post-restart uncertainty bypassed fixture through valid actor/fresh sink");
                                    unchanged();
                                    ++blocked;
                                }
                            ++uncertain;
                        }
            std::cout << "equipment post-restart safe failures/retries=" << safe << " uncertain=" << uncertain
                      << " blocked actor/sink retries=" << blocked << '\n';
        }

        static void checkRestartContinuationRecovery(
            const std::filesystem::path& scratch, bool allocations = false, bool commands = false)
        {
            EquipmentScratch directory(scratch);
            size_t recoveredFiles = 0, commits = 0, allocationFailures = 0;
            auto output = std::make_unique<const PlainEquipmentResult>();
            std::unique_ptr<const EquipmentSuccess> success;
            EquipmentBytes bytes;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                    for (auto failure : { FileFault::ReplaceError, FileFault::AfterReplace, FileFault::Barrier,
                             FileFault::ReadOpen, FileFault::ReadSize, FileFault::Read, FileFault::ReadEof, FileFault::ReadClose })
                    {
                        // Existing recovery coverage checks every uncertain I/O
                        // boundary. Allocation sweeps need its two complete file
                        // outcomes, not a duplicate sweep per equivalent fault.
                        if (allocations && failure != FileFault::ReplaceError && failure != FileFault::AfterReplace)
                            continue;
                        const auto path = scratch / "recovery.bin";
                        PlainEquipmentValues recovery;
                        EquipmentBytes acceptedFile;
                        {
                            PlainEquipmentFixture f(actor);
                            f.startContinuation(actor, continuationSave(actor, equip, true), path);
                            EquipmentFileSink file(path);
                            f.commitContinuation(actor, !equip, file, path, output, bytes, 0, commands ? &success : nullptr);
                            const auto prior = f.installedValues(actor);
                            const auto priorBytes = equipmentFileBytes(path);
                            const auto outputValue = *output;
                            const auto* outputStorage = output.get();
                            const auto* byteStorage = bytes.data();
                            const auto* successStorage = success.get();
                            const auto successValue = success ? *success : EquipmentSuccess{};
                            const auto command = f.equipmentCommand(actor, equip);
                            auto prepared = f.prepareContinuation(actor, equip);
                            PlainEquipmentValues saved;
                            prepared.exportValues(f.preparationContext(actor), saved);
                            const auto ids = referenceIds(saved);
                            const auto e = envelope(saved.mActor);
                            const EquipmentBindings bindings{ e, f.mStore, ids };
                            EquipmentBytes newBytes;
                            encodeEquipment(saved, bindings, newBytes);
                            require(priorBytes != newBytes && f.mActorEffects[actor].mListener.mCalls != 0,
                                "subsequent uncertain commit requires distinct state and prior committed effects");
                            const auto before = f.snapshot();
                            FileFaults faults{ failure, 17 };
                            const auto outcome = commands
                                ? executeEquipment(f, { command.mActor }, command, file, bindings, success, bytes, faults)
                                : f.commitEquipment(actor, f.mActors[actor]->getPtr(), std::move(prepared),
                                    file, bindings, output, bytes, faults);
                            require(outcome == TestPersistenceResult::Uncertain
                                    && f.mFailedClosed && file.failedClosed()
                                    && output.get() == outputStorage && *output == outputValue
                                    && success.get() == successStorage && (!success || *success == successValue)
                                    && bytes.data() == byteStorage && bytes == priorBytes,
                                "subsequent uncertain commit installed or published unaccepted operation");
                            f.unchanged(before);
                            acceptedFile = equipmentFileBytes(path);
                            recovery = failure == FileFault::ReplaceError ? prior : saved;
                            require(acceptedFile == (failure == FileFault::ReplaceError ? priorBytes : newBytes),
                                "subsequent uncertain commit left a partial actor-local file");
                            // An uncertain composition cannot reuse consumed restart
                            // authority even with bindings from another fresh fixture.
                            PlainEquipmentFixture fresh(actor);
                            std::unique_ptr<const PlainEquipmentValues> rejectedOutput;
                            EquipmentBytes rejectedBytes{ 'o', 'l', 'd' };
                            faults = {};
                            bool rejected = false;
                            try
                            {
                                f.restartEquipment(actor, f.mActors[actor]->getPtr(), path, bindings,
                                    fresh.restartBindings(recovery.mLastGenerated), rejectedOutput, rejectedBytes, faults);
                            }
                            catch (const std::invalid_argument& error)
                            {
                                rejected = !std::string_view(error.what()).empty();
                            }
                            require(rejected && !rejectedOutput && rejectedBytes == EquipmentBytes({ 'o', 'l', 'd' })
                                    && faults.mReads == 0 && equipmentFileBytes(path) == acceptedFile,
                                "uncertain fixture restarted in place");
                            f.unchanged(before);
                        } // All old live nodes, services, sinks and preparation are gone.

                        PlainEquipmentFixture recovered(actor);
                        recovered.seedValues(1 - actor);
                        // This actor belongs to the new fixture, not to the file.
                        recovered.mItems[1 - actor].getCellRef().setCount(actor == 0 ? -7 : 4);
                        recovered.mInventories[1 - actor].setSelectedEnchantItem(recovered.mInventories[1 - actor].begin());
                        recovered.installContinuationFile(actor, recovery, path, acceptedFile);
                        require(recovered.mActorEffects[actor].mListener.mCalls == 0
                                && recovered.mActorEffects[actor].mListener.mRemovals.empty()
                                && recovered.mActorEffects[actor].mInventoryUpdates == 0
                                && recovered.mActorEffects[actor].mNotifications.empty(),
                            "fresh recovery replayed previously committed or uncertain operation effects");
                        EquipmentFileSink freshSink(path);
                        const auto otherPath = scratch / "recovery-other.bin";
                        if (allocations)
                        {
                            const auto other = recovered.installedValues(1 - actor);
                            const auto ids = referenceIds(other);
                            const auto e = envelope(other.mActor);
                            EquipmentFileSink initial(otherPath);
                            EquipmentBytes priorBytes;
                            FileFaults faults;
                            require(initial.write(other, { e, recovered.mStore, ids }, priorBytes, faults)
                                    == TestPersistenceResult::Accepted,
                                "recovery allocation other actor file setup failed");
                        }
                        const bool nextEquip = !recovery.mSlots[InventoryStore::Slot_Shirt].isSet();
                        for (bool next : { nextEquip, !nextEquip })
                        {
                            if (allocations)
                                allocationFailures += recovered.continuationAllocations(actor, next, path, otherPath, commands);
                            else
                                recovered.commitContinuation(actor, next, freshSink, path, output, bytes, 0, commands ? &success : nullptr);
                            ++commits;
                        }
                        const auto actorBytes = equipmentFileBytes(path);
                        EquipmentFileSink otherSink(otherPath);
                        for (bool next : { true, false })
                        {
                            if (allocations)
                                allocationFailures += recovered.continuationAllocations(1 - actor, next, otherPath, path, commands);
                            else
                                recovered.commitContinuation(1 - actor, next, otherSink, otherPath, output, bytes, 0, commands ? &success : nullptr);
                            require(equipmentFileBytes(path) == actorBytes, "recovery continuation crossed actor files");
                            ++commits;
                        }
                        ++recoveredFiles;
                    }
            require((commands ? success && success->mCommand.mActor.mIndex != 0 : output && !output->mItems.empty())
                    && !bytes.empty(), "recovery publication borrowed destroyed owner");
            std::cout << "equipment subsequent uncertain fresh recoveries=" << recoveredFiles
                      << " isolated continuation commits=" << commits
                      << " allocation failures=" << allocationFailures << '\n';
        }

        void rejectContinuationBoundary(size_t actor, bool equip, std::string_view diagnostic,
            const std::filesystem::path& path, const std::filesystem::path& otherPath, bool commands = false)
        {
            const auto prior = installedValues(actor);
            const auto ids = referenceIds(prior);
            const auto e = envelope(prior.mActor);
            auto output = std::make_unique<const PlainEquipmentResult>(PlainEquipmentResult{
                prior.mActor, prior.mSlots, prior.mSelected, prior.mLastGenerated, {}, {} });
            const auto* outputStorage = output.get();
            const auto outputValue = *output;
            auto success = std::make_unique<const EquipmentSuccess>();
            const auto* successStorage = success.get();
            const auto successValue = *success;
            auto bytes = equipmentFileBytes(path);
            const auto bytesValue = bytes;
            const auto* bytesStorage = bytes.data();
            const auto otherBytes = equipmentFileBytes(otherPath);
            const auto before = snapshot();
            EquipmentFileSink fresh(path);
            FileFaults faults;
            Allocations::Trace trace;
            bool rejected = false;
            {
                Allocations::Observe observe(trace);
                try
                {
                    if (commands)
                    {
                        const auto command = equipmentCommand(actor, equip);
                        executeEquipment(*this, { command.mActor }, command, fresh, { e, mStore, ids }, success, bytes, faults);
                    }
                    else
                        commitEquipment(actor, mActors[actor]->getPtr(), prepareContinuation(actor, equip),
                            fresh, { e, mStore, ids }, output, bytes, faults);
                }
                catch (const std::invalid_argument& error)
                {
                    rejected = std::string_view(error.what()).find(diagnostic) != std::string_view::npos;
                }
            }
            require(rejected && !mFailedClosed && !fresh.failedClosed() && faults.mWrites == 0
                    && trace.visits(Allocations::Phase::Persistence) == 0
                    && trace.visits(Allocations::Phase::Installation) == 0
                    && trace.visits(Allocations::Phase::Publication) == 0
                    && trace.mOutstanding == 0 && trace.mTrackingOverflow == 0
                    && output.get() == outputStorage && *output == outputValue
                    && success.get() == successStorage && *success == successValue
                    && bytes.data() == bytesStorage && bytes == bytesValue
                    && equipmentFileBytes(path) == bytesValue && equipmentFileBytes(otherPath) == otherBytes
                    && !std::filesystem::exists(std::filesystem::path(path).concat(".tmp")),
                "continuation boundary failed without a diagnostic or changed output/files");
            unchanged(before); // Includes dormant members, exact IDs and both actors' effects.
            checkInstalledMembership(actor, prior);
        }

        static void checkRestartContinuationBoundaries(const std::filesystem::path& scratch, bool commands = false)
        {
            EquipmentScratch directory(scratch);
            size_t restarts = 0, recoveries = 0, rejected = 0, commits = 0;
            std::unique_ptr<const EquipmentSuccess> success;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool capacity : { true, false })
                    for (bool split : { true, false })
                        for (auto fault : { FileFault::None, FileFault::ReplaceError, FileFault::AfterReplace })
                        {
                            auto saved = continuationSave(actor, false, true);
                            saved.mSlots[InventoryStore::Slot_Shirt] = {};
                            for (auto& object : saved.mObjects)
                                object.mRef.mCount = 0;
                            saved.mObjects.front().mRef.mCount = (actor == 0 ? 1 : -1) * (split ? 3 : 1);
                            saved.mSelected = saved.mObjects.back().mRef.mRefNum;
                            if (capacity)
                            {
                                while (saved.mObjects.size() < PreparedPlainEquipment::MaxItems)
                                {
                                    auto dormant = saved.mObjects.back();
                                    dormant.mRef.mRefNum = { ++saved.mLastGenerated.mIndex, -1 };
                                    saved.mObjects.push_back(std::move(dormant));
                                }
                            }
                            else
                                saved.mLastGenerated = { std::numeric_limits<uint32_t>::max() - (split ? 1u : 0u),
                                    std::numeric_limits<int32_t>::min() };
                            const auto path = scratch / "boundary.bin";
                            const auto otherPath = scratch / "boundary-other.bin";
                            EquipmentBytes accepted;
                            PlainEquipmentValues recovery;
                            {
                                PlainEquipmentFixture f(actor);
                                f.startContinuation(actor, saved, path);
                                EquipmentFileSink file(path);
                                std::unique_ptr<const PlainEquipmentResult> output;
                                EquipmentBytes bytes;
                                if (fault == FileFault::None)
                                {
                                    f.commitContinuation(actor, true, file, path, output, bytes, 0, commands ? &success : nullptr);
                                    recovery = f.installedValues(actor);
                                    accepted = bytes;
                                    ++commits;
                                }
                                else
                                {
                                    auto prepared = f.prepareContinuation(actor, true);
                                    PlainEquipmentValues next;
                                    prepared.exportValues(f.preparationContext(actor), next);
                                    const auto ids = referenceIds(next);
                                    const auto e = envelope(next.mActor);
                                    const EquipmentBindings bindings{ e, f.mStore, ids };
                                    EquipmentBytes newBytes;
                                    encodeEquipment(next, bindings, newBytes);
                                    const auto priorBytes = equipmentFileBytes(path);
                                    output = std::make_unique<const PlainEquipmentResult>(prepared.result());
                                    const auto* outputStorage = output.get();
                                    const auto outputValue = *output;
                                    bytes = priorBytes;
                                    const auto* byteStorage = bytes.data();
                                    const auto before = f.snapshot();
                                    FileFaults faults{ fault, 17 };
                                    success = std::make_unique<const EquipmentSuccess>();
                                    const auto* successStorage = success.get();
                                    const auto successValue = *success;
                                    const auto command = f.equipmentCommand(actor, true);
                                    const auto outcome = commands
                                        ? executeEquipment(f, { command.mActor }, command, file, bindings, success, bytes, faults)
                                        : f.commitEquipment(actor, f.mActors[actor]->getPtr(), std::move(prepared),
                                            file, bindings, output, bytes, faults);
                                    require(outcome == TestPersistenceResult::Uncertain
                                            && f.mFailedClosed && file.failedClosed() && output.get() == outputStorage
                                            && *output == outputValue && bytes.data() == byteStorage && bytes == priorBytes
                                            && success.get() == successStorage && *success == successValue,
                                        "boundary uncertain commit installed or published");
                                    f.unchanged(before);
                                    recovery = fault == FileFault::ReplaceError ? saved : next;
                                    accepted = equipmentFileBytes(path);
                                    require(accepted == (fault == FileFault::ReplaceError ? priorBytes : newBytes),
                                        "boundary recovery did not retain a complete prior/new file");
                                    ++recoveries;
                                }
                            } // Recover only owned values into another explicitly fresh fixture.
                            PlainEquipmentFixture f(actor);
                            f.seedValues(1 - actor);
                            // Its unrelated actor needs no new ID, even when the
                            // restored shared generation counter is exhausted.
                            f.mItems[1 - actor].getCellRef().setCount(actor == 0 ? -1 : 1);
                            f.installContinuationFile(actor, recovery, path, accepted);
                            ++restarts;
                            {
                                const auto other = f.installedValues(1 - actor);
                                const auto ids = referenceIds(other);
                                const auto e = envelope(other.mActor);
                                EquipmentFileSink initial(otherPath);
                                EquipmentBytes bytes;
                                FileFaults faults;
                                require(initial.write(other, { e, f.mStore, ids }, bytes, faults)
                                        == TestPersistenceResult::Accepted,
                                    "boundary other actor file setup failed");
                            }
                            EquipmentFileSink fresh(path);
                            std::unique_ptr<const PlainEquipmentResult> output;
                            EquipmentBytes bytes;
                            // Prior-file recovery still has the last permitted
                            // split available; new-file recovery already used it.
                            if (!recovery.mSlots[InventoryStore::Slot_Shirt].isSet())
                            {
                                f.commitContinuation(actor, true, fresh, path, output, bytes, 0, commands ? &success : nullptr);
                                ++commits;
                            }
                            if (capacity && split)
                            {
                                require(f.installedValues(actor).mObjects.size() == PlainEquipmentValues::MaxItems
                                        && f.mWorld.mPtrRegistry.mIndex.size() == PlainEquipmentValues::MaxItems + 3,
                                    "64-node split did not preserve the complete 65-node saved membership");
                                // Even unequip without a split remains outside the
                                // preparation bound. Do not prune dormant nodes.
                                for (bool equip : { false, true })
                                {
                                    f.rejectContinuationBoundary(actor, equip, "bounded plain clothing", path, otherPath, commands);
                                    ++rejected;
                                }
                            }
                            else
                            {
                                f.commitContinuation(actor, false, fresh, path, output, bytes, 0, commands ? &success : nullptr);
                                ++commits;
                                if (!capacity && split)
                                {
                                    require(f.mWorld.getLastGeneratedRefNum()
                                            == ESM::RefNum{ std::numeric_limits<uint32_t>::max(),
                                                std::numeric_limits<int32_t>::min() },
                                        "last split did not consume exactly the final generation");
                                    f.rejectContinuationBoundary(actor, true, "counter exhausted", path, otherPath, commands);
                                    ++rejected;
                                }
                                else
                                {
                                    const auto counter = f.mWorld.getLastGeneratedRefNum();
                                    const auto nodes = f.installedValues(actor).mObjects.size();
                                    f.commitContinuation(actor, true, fresh, path, output, bytes, 0, commands ? &success : nullptr);
                                    f.commitContinuation(actor, false, fresh, path, output, bytes, 0, commands ? &success : nullptr);
                                    commits += 2;
                                    require(f.mWorld.getLastGeneratedRefNum() == counter
                                            && f.installedValues(actor).mObjects.size() == nodes
                                            && (!capacity || nodes == PreparedPlainEquipment::MaxItems),
                                        "no-split continuation consumed generation or changed raw membership");
                                }
                            }
                            const auto actorFile = equipmentFileBytes(path);
                            EquipmentFileSink other(otherPath);
                            for (bool equip : { true, false })
                            {
                                f.commitContinuation(1 - actor, equip, other, otherPath, output, bytes, 0, commands ? &success : nullptr);
                                require(equipmentFileBytes(path) == actorFile,
                                    "boundary continuation changed restored actor file");
                                ++commits;
                            }
                        }
            std::cout << "equipment boundary fresh restarts=" << restarts << " prior/new recoveries=" << recoveries
                      << " visible rejections=" << rejected << " isolated commits=" << commits << '\n';
        }

        static void checkExport()
        {
            PlainEquipmentValues retained;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool single : { false, true })
                    for (bool equip : { true, false })
                    {
                        PlainEquipmentFixture f;
                        if (single)
                            f.mItems[actor].getCellRef().setCount(actor == 0 ? 1 : -1);
                        auto expected = f.seedValues(actor);
                        auto& inventory = f.mInventories[actor];
                        inventory.setSelectedEnchantItem(inventory.begin());
                        if (!equip)
                            inventory.equip(InventoryStore::Slot_Shirt, inventory.begin(), f.context(actor, actor));
                        f.mEvents.clear();
                        const auto before = f.snapshot();
                        auto prepared = f.prepare(actor, equip);
                        const auto result = prepared.result();
                        prepared.exportValues(f.preparationContext(actor), retained);
                        require(retained.mActor == result.mActor && retained.mSlots[InventoryStore::Slot_Shirt] == result.mSlots[InventoryStore::Slot_Shirt]
                                && retained.mSelected == result.mSelected
                                && retained.mLastGenerated == result.mLastGenerated
                                && retained.mObjects.size() == result.mItems.size(),
                            "equipment export lost metadata or dormant membership");
                        for (size_t i = 0; i < retained.mObjects.size(); ++i)
                        {
                            auto node = expected;
                            node.mRef.mRefNum = result.mItems[i].mIdentity;
                            node.mRef.mCount = result.mItems[i].mCount;
                            if (i != 0)
                                node.mFlags = 0; // Stock split clears activation flags only on the new stack.
                            require(sameObject(retained.mObjects[i], node), "equipment export lost full owned values");
                        }
                        require(prepared.result() == result, "equipment export changed captured effect intents");
                        f.unchanged(before);
                    }
            require(!retained.mObjects.empty() && retained.mObjects[0].mRef.mOwner == "shirt_owner"
                    && retained.mObjects[0].mAnimationState.mScriptedAnims[0].mLoopCount == 0x100000002ull,
                "equipment exported values did not survive preparation/content destruction");
            std::cout << "equipment full-value exports=8\n";
        }

        static std::vector<ESM::RefId> referenceIds(const PlainEquipmentValues& values)
        {
            std::vector<ESM::RefId> ids;
            if (values.mNpcStats)
            {
                ids.push_back(values.mNpcStats->mBase);
                for (const auto id : values.mNpcStats->mSpells)
                    if (!id.empty())
                        ids.push_back(id);
            }
            for (const auto& object : values.mObjects)
                for (const auto& id : { object.mRef.mRefID, object.mRef.mOwner, object.mRef.mSoul, object.mRef.mFaction,
                         object.mRef.mKey, object.mRef.mTrap })
                    if (!id.empty() && std::find(ids.begin(), ids.end(), id) == ids.end())
                        ids.push_back(id);
            return ids;
        }

        static EquipmentEnvelope envelope(ESM::RefNum actor)
        {
            return { "synthetic-equipment-runtime-1", { 1, 2, 3 }, actor };
        }

        static void checkCodecEncode()
        {
            EquipmentBytes retained;
            for (size_t actor = 0; actor < 2; ++actor)
            {
                PlainEquipmentFixture f;
                f.seedValues(actor);
                auto prepared = f.prepare(actor, true);
                const auto effects = prepared.result();
                PlainEquipmentValues values;
                prepared.exportValues(f.preparationContext(actor), values);
                const auto ids = referenceIds(values);
                const auto e = envelope(values.mActor);
                const EquipmentBindings bindings{ e, f.mStore, ids };
                const auto before = f.snapshot();
                encodeEquipment(values, bindings, retained);
                EquipmentBytes again;
                encodeEquipment(values, bindings, again);
                require(!retained.empty() && retained == again && retained.size() < MaxEquipmentObjectBytes,
                    "equipment encoding is empty, oversized or nondeterministic");
                const auto saved = retained;
                const auto* storage = retained.data();
                values.mActor = f.mActors[1 - actor]->getPtr().getCellRef().getRefNum();
                f.reject([&] { encodeEquipment(values, bindings, retained); }, "owner");
                require(retained == saved && retained.data() == storage && prepared.result() == effects,
                    "equipment encode rejection changed prior bytes or effects");
                f.unchanged(before);
            }
            require(!retained.empty(), "equipment bytes did not survive fixture destruction");
            std::cout << "equipment deterministic owned encodes=2\n";
        }

        static void checkFileWrite(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            PlainEquipmentFixture f;
            for (size_t actor = 0; actor < 2; ++actor)
            {
                f.seedValues(actor);
                auto prepared = f.prepare(actor, true);
                const auto effects = prepared.result();
                const auto before = f.snapshot();
                PlainEquipmentValues saved;
                prepared.exportValues(f.preparationContext(actor), saved);
                const auto ids = referenceIds(saved);
                const auto e = envelope(saved.mActor);
                const EquipmentBindings bindings{ e, f.mStore, ids };
                const auto path = scratch / (actor == 0 ? "actor-a.bin" : "actor-b.bin");
                EquipmentFileSink file(path);
                EquipmentBytes output{ 'o', 'l', 'd' }, expected;
                encodeEquipment(saved, bindings, expected);
                FileFaults faults{ FileFault::None, 17 };
                require(file.write(saved, bindings, output, faults) == TestPersistenceResult::Accepted
                        && !file.failedClosed() && output == expected && equipmentFileBytes(path) == expected
                        && faults.mWrites > 1 && faults.mReads > 1,
                    "equipment file did not persist complete encoded values with short I/O");
                PlainEquipmentValues decoded;
                decodeEquipment(output, bindings, decoded);
                require(sameValues(saved, decoded), "equipment file write lost supported values");
                const auto* storage = output.data();
                auto invalid = saved;
                invalid.mActor = f.mActors[1 - actor]->getPtr().getCellRef().getRefNum();
                faults = {};
                f.reject([&] { file.write(invalid, bindings, output, faults); }, "owner");
                require(output == expected && output.data() == storage && faults.mWrites == 0
                        && equipmentFileBytes(path) == expected && prepared.result() == effects,
                    "equipment binding rejection touched file/output/effects");
                f.unchanged(before);
            }
            std::cout << "equipment bound file writes=2\n";
        }

        static void checkRestore(bool codec = false, const std::filesystem::path& scratch = {})
        {
            std::optional<EquipmentScratch> directory;
            if (!scratch.empty())
                directory.emplace(scratch);
            size_t roundTrips = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (int variant = 0; variant < 8; ++variant)
                {
                    PlainEquipmentFixture f;
                    f.seedValues(actor);
                    auto& inventory = f.mInventories[actor];
                    const bool equip = variant < 3 || variant >= 6;
                    if (variant == 0 || variant == 3 || variant == 7)
                        f.mItems[actor].getCellRef().setCount(actor == 0 ? 1 : -1);
                    if (!equip)
                        inventory.equip(InventoryStore::Slot_Shirt, inventory.begin(), f.context(actor, actor));
                    if (variant == 5)
                        std::next(inventory.begin())->getCellRef().setSoul(ESM::RefId::stringRefId("different_soul"));
                    if (variant == 2 || variant == 6)
                    {
                        const size_t nodes = variant == 6 ? PreparedPlainEquipment::MaxItems - 1 : 1;
                        for (size_t i = 0; i < nodes; ++i)
                        {
                            auto dormant = inventory.addNewStack(f.mItems[actor], 1);
                            dormant->getCellRef().unsetRefNum();
                            f.mWorld.registerPtr(*dormant);
                            dormant->getCellRef() = dormant->getCellRef().copyWithCount(0);
                            inventory.mSelectedEnchantItem = dormant;
                        }
                    }
                    else
                        inventory.setSelectedEnchantItem(inventory.begin());
                    // Deliberately above every surviving identity; never infer it.
                    f.mWorld.setLastGeneratedRefNum({ 900, -2 });
                    if (variant == 6)
                        f.mWorld.setLastGeneratedRefNum({ std::numeric_limits<uint32_t>::max(), -1 });
                    if (variant == 7)
                        f.mWorld.setLastGeneratedRefNum(
                            { std::numeric_limits<uint32_t>::max(), std::numeric_limits<int32_t>::min() });
                    f.mEvents.clear();
                    const auto before = f.snapshot();
                    PlainEquipmentValues saved;
                    {
                        auto prepared = f.prepare(actor, equip);
                        const auto effects = prepared.result();
                        prepared.exportValues(f.preparationContext(actor), saved);
                        require(prepared.result() == effects, "equipment round trip altered prepared effects");
                    }
                    EquipmentBytes bytes;
                    std::unique_ptr<const RestoredPlainEquipment> fromFile;
                    if (codec)
                    {
                        // Exercise stock clamping/omissions, including fields
                        // whose door/lock switch is off and negative anim time.
                        auto& object = saved.mObjects[0];
                        object.mRef.mScale = actor == 0 ? 0.125f : 8.f;
                        object.mRef.mTeleport = false;
                        object.mRef.mIsLocked = false;
                        object.mAnimationState.mScriptedAnims[0].mTime = -3.5f;
                        if (directory)
                        {
                            auto shirt = *f.mItems[actor].get<ESM::Clothing>()->mBase;
                            shirt.mId = ESM::RefId::stringRefId("equipment_file_second_shirt");
                            f.mStore.insertStatic(shirt);
                            object.mRef.mRefID = shirt.mId;
                        }
                        const auto expected = saved;
                        const auto ids = referenceIds(saved);
                        const auto e = envelope(saved.mActor);
                        const EquipmentBindings bindings{ e, f.mStore, ids };
                        encodeEquipment(saved, bindings, bytes);
                        decodeEquipment(bytes, bindings, saved); // Replace a nonempty output.
                        require(sameValues(saved, expected), "equipment byte codec lost supported values");
                        if (directory)
                        {
                            const auto path = scratch / "equipment.bin";
                            EquipmentFileSink file(path);
                            EquipmentBytes committed;
                            FileFaults faults{ FileFault::None, 17 };
                            require(file.write(saved, bindings, committed, faults) == TestPersistenceResult::Accepted
                                    && committed == bytes,
                                "equipment restart fixture write failed");
                            faults = { FileFault::None, 13 };
                            require(restartEquipmentFile(path, bindings, fromFile, faults) == FileReadResult::Read
                                    && faults.mReads > 1,
                                "equipment detached file restart failed");
                            PlainEquipmentValues fileValues;
                            fromFile->exportValues(fileValues);
                            require(sameValues(fileValues, expected), "equipment file restart lost complete values");
                        }
                    }
                    auto restored = RestoredPlainEquipment::restore(saved, f.mStore, saved.mActor);
                    PlainEquipmentValues again;
                    auto moved = std::move(restored);
                    moved.exportValues(again);
                    require(sameValues(saved, again),
                        "equipment export/restore/export lost values, slot, selection or exact counter");
                    if (codec)
                    {
                        EquipmentBytes reencoded;
                        const auto ids = referenceIds(again);
                        const auto e = envelope(again.mActor);
                        encodeEquipment(again, { e, f.mStore, ids }, reencoded);
                        require(bytes == reencoded, "equipment restored re-encoding changed bytes");
                    }
                    if (variant == 6)
                        require(again.mObjects.size() == PlainEquipmentValues::MaxItems
                                && again.mLastGenerated == ESM::RefNum{ 0, -2 },
                            "equipment maximum split membership/counter rollover changed");
                    if (variant == 2)
                        require(again.mObjects[1].mRef.mCount == 0 && again.mSelected == again.mObjects[1].mRef.mRefNum,
                            "equipment restore lost dormant selection");
                    // The restored stock nodes own all mutable values independently.
                    saved.mObjects[0].mRef.mGlobalVariable = "changed input";
                    saved.mObjects[0].mAnimationState.mScriptedAnims.clear();
                    PlainEquipmentValues independent;
                    moved.exportValues(independent);
                    require(sameValues(again, independent), "restored equipment aliased mutable input values");
                    if (fromFile)
                    {
                        fromFile->exportValues(independent);
                        require(sameValues(again, independent), "file restart borrowed mutable input values");
                        EquipmentBytes reencoded;
                        const auto ids = referenceIds(independent);
                        const auto e = envelope(independent.mActor);
                        encodeEquipment(independent, { e, f.mStore, ids }, reencoded);
                        require(reencoded == bytes, "equipment file restart re-encoding changed saved bytes");
                    }
                    f.unchanged(before);
                    ++roundTrips;
                }
            std::cout << "equipment " << (directory ? "file/detached" : codec ? "byte/detached" : "detached")
                      << " round trips=" << roundTrips
                      << '\n';
        }

        static uint32_t numberAt(const EquipmentBytes& bytes, size_t offset)
        {
            require(offset + 4 <= bytes.size(), "test field offset is outside equipment bytes");
            uint32_t value = 0;
            for (size_t i = 0; i < 4; ++i)
                value |= static_cast<uint32_t>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
            return value;
        }

        static void putNumber(EquipmentBytes& bytes, size_t offset, uint32_t value)
        {
            require(offset + 4 <= bytes.size(), "test mutation is outside equipment bytes");
            for (size_t i = 0; i < 4; ++i)
                bytes[offset + i] = static_cast<char>(value >> (8 * i));
        }

        struct ByteField
        {
            size_t mRecord, mData, mSize;
        };

        static ByteField fieldAt(const EquipmentBytes& bytes, uint32_t tag, size_t occurrence = 0)
        {
            for (size_t record = 0; record < bytes.size();)
            {
                const size_t end = record + 16 + numberAt(bytes, record + 4);
                for (size_t field = record + 16; field < end;)
                {
                    const auto size = numberAt(bytes, field + 4);
                    if (numberAt(bytes, field) == tag && occurrence-- == 0)
                        return { record, field + 8, size };
                    field += 8 + size;
                }
                record = end;
            }
            throw std::runtime_error("equipment test field missing: " + std::to_string(tag));
        }

        static void replaceField(EquipmentBytes& bytes, uint32_t tag, std::span<const char> replacement)
        {
            const auto field = fieldAt(bytes, tag);
            const auto recordSize = numberAt(bytes, field.mRecord + 4);
            bytes.erase(bytes.begin() + field.mData, bytes.begin() + field.mData + field.mSize);
            bytes.insert(bytes.begin() + field.mData, replacement.begin(), replacement.end());
            putNumber(bytes, field.mData - 4, static_cast<uint32_t>(replacement.size()));
            putNumber(bytes, field.mRecord + 4, static_cast<uint32_t>(recordSize - field.mSize + replacement.size()));
        }

        static void checkCodecGuards()
        {
            size_t rejected = 0;
            for (size_t actor = 0; actor < 2; ++actor)
            {
                PlainEquipmentFixture f;
                f.seedValues(actor);
                auto& inventory = f.mInventories[actor];
                inventory.setInvListener(&f.mListener);
                inventory.setContListener(&f.mListener);
                auto prepared = f.prepare(actor, true);
                PlainEquipmentValues saved, output;
                prepared.exportValues(f.preparationContext(actor), saved);
                f.prepare(1 - actor, true).exportValues(f.preparationContext(1 - actor), output);
                const auto ids = referenceIds(saved);
                const auto e = envelope(saved.mActor);
                const EquipmentBindings bindings{ e, f.mStore, ids };
                EquipmentBytes good;
                encodeEquipment(saved, bindings, good);
                EquipmentBytes byteOutput{ 'p', 'r', 'i', 'o', 'r' };
                const auto byteValue = byteOutput;
                const auto* byteStorage = byteOutput.data();
                const auto outputValue = output;
                const auto* outputStorage = output.mObjects.data();
                auto restored = RestoredPlainEquipment::restore(output, f.mStore, output.mActor);
                const auto* restoredStorage = restored.mState.get();
                const auto effects = prepared.result();
                const auto* effectStorage = prepared.result().mEffects.data();
                const auto before = f.snapshot();
                const auto unchanged = [&] {
                    require(output.mObjects.data() == outputStorage && sameValues(output, outputValue)
                            && byteOutput.data() == byteStorage && byteOutput == byteValue
                            && restored.mState.get() == restoredStorage && prepared.result() == effects
                            && prepared.result().mEffects.data() == effectStorage,
                        "equipment codec rejection changed output storage/value or captured effects");
                    PlainEquipmentValues retained;
                    restored.exportValues(retained);
                    require(sameValues(retained, outputValue), "codec rejection changed restored nodes");
                    f.unchanged(before);
                };
                int malformedCase = -1;
                const auto rejectBytes = [&](std::span<const char> bytes, const EquipmentBindings& expected,
                                             bool preflightOnly = true) {
                    Allocations::Trace trace;
                    bool failed = false;
                    {
                        Allocations::Observe observe(trace);
                        try
                        {
                            decodeEquipment(bytes, expected, output);
                        }
                        catch (const std::exception&)
                        {
                            failed = true;
                        }
                    }
                    if (!failed || trace.mOutstanding != 0)
                        std::cerr << "equipment malformed case=" << malformedCase << " rejected=" << failed
                                  << " outstanding=" << trace.mOutstanding << '\n';
                    require(failed && trace.mOutstanding == 0, "malformed equipment bytes accepted or leaked");
                    // The sole permitted preflight allocation is the exception's
                    // diagnostic. No stream/object/string storage may be staged.
                    if (preflightOnly)
                        require(trace.mTotal <= 1, "equipment preflight allocated external data before rejection");
                    unchanged();
                    ++rejected;
                };
                for (size_t size = 0; size < good.size(); ++size)
                    rejectBytes(std::span(good).first(size), bindings);
                auto bad = good;
                bad.push_back('x');
                rejectBytes(bad, bindings);
                bad.assign(MaxEquipmentBytes + 1, 0);
                rejectBytes(bad, bindings);
                for (int test = 0; test < 40; ++test)
                {
                    malformedCase = test;
                    bad = good;
                    const auto field = [&](const char (&tag)[5], size_t occurrence = 0) {
                        return fieldAt(bad, ESM::fourCC(tag), occurrence).mData;
                    };
                    bool preflightOnly = true;
                    switch (test)
                    {
                        case 0:
                            putNumber(bad, 4, 0xffffffff);
                            break;
                        case 1:
                            putNumber(bad, 8, 1);
                            break;
                        case 2:
                            putNumber(bad, field("FORM"), ESM::DefaultFormatVersion);
                            break;
                        case 3:
                            putNumber(bad, field("HEDR") + 8, 0xffffffff);
                            break;
                        case 4:
                            putNumber(bad, field("HEDR") + 16, 0);
                            break;
                        case 5:
                            putNumber(bad, field("FVER"), EquipmentFormatVersion + 1);
                            break;
                        case 6:
                            bad[field("RUNT")] ^= 1;
                            break;
                        case 7:
                            bad[field("CONT")] ^= 1;
                            break;
                        case 8:
                            putNumber(bad, field("ACTR"), output.mActor.mIndex);
                            break;
                        case 9:
                            putNumber(bad, field("SIZE"), PlainEquipmentValues::MaxItems + 1);
                            break;
                        case 10:
                            putNumber(bad, field("SHRT"), output.mActor.mIndex);
                            break;
                        case 11:
                            putNumber(bad, field("SELE") + 4, 0);
                            break;
                        case 12:
                            putNumber(bad, field("LGEN") + 4, 0);
                            break;
                        case 13:
                            putNumber(bad, field("LGEN"), 1);
                            break;
                        case 14:
                            putNumber(bad, field("FRMR"), saved.mActor.mIndex);
                            break;
                        case 15:
                            putNumber(bad, field("FRMR", 1), saved.mObjects[0].mRef.mRefNum.mIndex);
                            break;
                        case 16:
                            bad[field("NAME") + 1] = '!';
                            break;
                        case 17:
                            bad[field("ANAM")] = static_cast<char>(ESM::RefIdType::SizedString);
                            break;
                        case 18:
                            putNumber(bad, field("NAME") - 4, 0xffffffff);
                            break;
                        case 19:
                            bad[field("BNAM")] = 0;
                            break;
                        case 20:
                            bad[field("BNAM") + fieldAt(bad, ESM::fourCC("BNAM")).mSize - 1] = '!';
                            break;
                        case 21:
                            putNumber(bad, field("NAM9"), 0x80000000);
                            break;
                        case 22:
                            putNumber(bad, field("XSCL") - 8, ESM::fourCC("HLOC"));
                            break;
                        case 23:
                            bad[field("HCUS")] = 1;
                            break;
                        case 24:
                            bad[field("ABST")] = 2;
                            break;
                        case 25:
                            bad[field("XSAV") + 8] = 2;
                            break;
                        case 26:
                            putNumber(bad, field("COUN") - 4, 4);
                            break;
                        case 27:
                            putNumber(bad, field("XTIM") - 8, ESM::fourCC("TIME"));
                            break;
                        case 28:
                            putNumber(bad, field("DATA") - 4, 20);
                            break;
                        case 29:
                            putNumber(bad, field("XSAV"), 0x7fc00000);
                            preflightOnly = false;
                            break;
                        case 30:
                            putNumber(bad, field("FLAG"), 8);
                            preflightOnly = false;
                            break;
                        case 31:
                            putNumber(bad, field("XPOS"), 0x7fc00000);
                            preflightOnly = false;
                            break;
                        case 32:
                            putNumber(bad, field("XTIM"), 0x7fc00000);
                            preflightOnly = false;
                            break;
                        case 33:
                            putNumber(bad, field("XSCL"), std::bit_cast<uint32_t>(1.75f));
                            preflightOnly = false;
                            break;
                        case 34:
                            putNumber(bad, field("TIME"), std::bit_cast<uint32_t>(1.5f));
                            preflightOnly = false;
                            break;
                        case 35:
                            replaceField(bad, ESM::fourCC("ANIS"), std::string(PlainEquipmentValues::MaxText + 1, 'x'));
                            break;
                        case 36:
                            replaceField(bad, ESM::fourCC("XDST"), std::string(PlainEquipmentValues::MaxText + 1, 'x'));
                            break;
                        case 37:
                            replaceField(bad, ESM::fourCC("FRMR"), {});
                            break;
                        case 38:
                        {
                            const auto value = fieldAt(bad, ESM::fourCC("XSCL"));
                            const EquipmentBytes duplicate(
                                bad.begin() + value.mData - 8, bad.begin() + value.mData + value.mSize);
                            bad.insert(bad.begin() + value.mData + value.mSize, duplicate.begin(), duplicate.end());
                            putNumber(bad, value.mRecord + 4,
                                numberAt(bad, value.mRecord + 4) + static_cast<uint32_t>(duplicate.size()));
                            break;
                        }
                        case 39:
                        {
                            const auto value = fieldAt(bad, ESM::fourCC("FRMR"));
                            const auto oldSize = numberAt(bad, value.mRecord + 4);
                            bad.insert(
                                bad.begin() + value.mRecord + 16 + oldSize, MaxEquipmentObjectBytes + 1 - oldSize, 0);
                            putNumber(bad, value.mRecord + 4, MaxEquipmentObjectBytes + 1);
                            break;
                        }
                    }
                    rejectBytes(bad, bindings, preflightOnly);
                }
                for (int test = 0; test < 9; ++test)
                {
                    malformedCase = 40 + test;
                    auto foreign = e;
                    auto foreignIds = ids;
                    switch (test)
                    {
                        case 0:
                            foreign.mRuntime += "other";
                            break;
                        case 1:
                            foreign.mContent[0] ^= 1;
                            break;
                        case 2:
                            foreign.mActor = output.mActor;
                            break;
                        case 3:
                            foreign.mRuntime.clear();
                            break;
                        case 4:
                            foreign.mRuntime.assign(129, 'x');
                            break;
                        case 5:
                            foreign.mContent.fill(0);
                            break;
                        case 6:
                            foreign.mActor = {};
                            break;
                        case 7:
                            foreignIds.clear();
                            break;
                        case 8:
                            foreignIds.resize(MaxEquipmentReferenceIds + 1, ids[0]);
                            break;
                    }
                    rejectBytes(good, { foreign, f.mStore, foreignIds });
                }
                ESMStore foreignContent;
                rejectBytes(good, { e, foreignContent, ids });
                auto* base = const_cast<ESM::Clothing*>(f.mItems[actor].get<ESM::Clothing>()->mBase);
                base->mScript = ESM::RefId::stringRefId("unsupported_equipment_script");
                rejectBytes(good, bindings);
                base->mScript = {};
                for (int test = 0; test < 6; ++test)
                {
                    auto invalid = saved;
                    if (test == 0)
                        invalid.mActor = output.mActor;
                    if (test == 1)
                        invalid.mObjects.resize(PlainEquipmentValues::MaxItems + 1);
                    if (test == 2)
                        invalid.mObjects[0].mAnimationState.mScriptedAnims.resize(257);
                    if (test == 3)
                        invalid.mObjects[0].mRef.mGlobalVariable.assign(4097, 'x');
                    if (test == 4)
                        invalid.mObjects[0].mActorIdConverter = reinterpret_cast<ESM::ActorIdConverter*>(&f);
                    if (test == 5)
                        invalid.mObjects[0].mRef.mOwner = ESM::RefId::stringRefId("unbound_equipment_owner");
                    bool failed = false;
                    try
                    {
                        encodeEquipment(invalid, bindings, byteOutput);
                    }
                    catch (const std::invalid_argument&)
                    {
                        failed = true;
                    }
                    require(failed, "equipment encoder accepted invalid values");
                    unchanged();
                    ++rejected;
                }
                // Rejection cannot poison a subsequent complete owned result.
                decodeEquipment(good, bindings, output);
                require(sameValues(output, saved), "equipment codec retry lost values");
            }
            std::cout << "equipment byte rejection guards=" << rejected << '\n';
        }

        static void checkCodecBounds()
        {
            size_t cases = 0;
            for (size_t actor = 0; actor < 2; ++actor)
            {
                PlainEquipmentFixture f;
                f.seedValues(actor);
                PlainEquipmentValues values;
                auto prepared = f.prepare(actor, true);
                prepared.exportValues(f.preparationContext(actor), values);
                const auto effects = prepared.result();
                const auto before = f.snapshot();
                auto& object = values.mObjects[0];
                object.mRef.mGlobalVariable.assign(PlainEquipmentValues::MaxText, 'g');
                object.mRef.mDestCell.assign(PlainEquipmentValues::MaxText, 'd');
                auto animation = object.mAnimationState.mScriptedAnims[0];
                animation.mGroup.assign(PlainEquipmentValues::MaxText, 'a');
                animation.mTime = -2;
                object.mAnimationState.mScriptedAnims.assign(PlainEquipmentValues::MaxAnimations, animation);
                // Distinct clothing base and maximum trusted reference text.
                auto shirt = *f.mItems[actor].get<ESM::Clothing>()->mBase;
                shirt.mId = ESM::RefId::stringRefId(std::string(PlainEquipmentValues::MaxText, 's'));
                f.mStore.insertStatic(shirt);
                object.mRef.mRefID = shirt.mId;
                object.mRef.mOwner = shirt.mId;
                object.mRef.mSoul = shirt.mId;
                object.mRef.mFaction = shirt.mId;
                object.mRef.mKey = shirt.mId;
                object.mRef.mTrap = shirt.mId;
                auto ids = referenceIds(values);
                const auto e = envelope(values.mActor);
                const EquipmentBindings bindings{ e, f.mStore, ids };
                EquipmentBytes bytes;
                encodeEquipment(values, bindings, bytes);
                PlainEquipmentValues decoded;
                decodeEquipment(bytes, bindings, decoded);
                require(sameValues(values, decoded), "equipment codec rejected/lost maximum supported text/animations");
                auto restored = RestoredPlainEquipment::restore(decoded, f.mStore, e.mActor);
                restored.exportValues(decoded);
                require(sameValues(values, decoded), "maximum equipment values changed on detached restore");
                ++cases;

                // External animation count is implicit in repeated stock fields.
                // Insert one complete group, updating its enclosing record size.
                auto bad = bytes;
                const auto first = fieldAt(bad, ESM::fourCC("ANIS"));
                const auto second = fieldAt(bad, ESM::fourCC("ANIS"), 1);
                const EquipmentBytes group(bad.begin() + first.mData - 8, bad.begin() + second.mData - 8);
                bad.insert(bad.begin() + first.mData - 8, group.begin(), group.end());
                putNumber(
                    bad, first.mRecord + 4, numberAt(bad, first.mRecord + 4) + static_cast<uint32_t>(group.size()));
                const auto* storage = decoded.mObjects.data();
                Allocations::Trace trace;
                bool rejected = false;
                {
                    Allocations::Observe observe(trace);
                    try
                    {
                        decodeEquipment(bad, bindings, decoded);
                    }
                    catch (const std::invalid_argument&)
                    {
                        rejected = true;
                    }
                }
                require(rejected && trace.mTotal <= 1 && trace.mOutstanding == 0 && decoded.mObjects.data() == storage
                        && sameValues(values, decoded),
                    "oversized equipment animation list allocated or changed output");
                ++cases;

                // Empty equipment remains a complete actor/counter-bound state.
                values.mObjects.clear();
                values.mSlots[InventoryStore::Slot_Shirt] = {};
                values.mSelected = {};
                encodeEquipment(values, bindings, bytes);
                decodeEquipment(bytes, bindings, decoded);
                require(sameValues(values, decoded), "empty equipment lost exact metadata");
                ++cases;
                require(prepared.result() == effects, "equipment bound checks changed captured effects");
                f.unchanged(before);
            }
            // Retain bytes after every source fixture and input value is gone.
            EquipmentBytes bytes;
            EquipmentEnvelope e;
            std::vector<ESM::RefId> ids;
            PlainEquipmentValues expected;
            {
                PlainEquipmentFixture source;
                source.seedValues(0);
                PlainEquipmentValues input;
                source.prepare(0, true).exportValues(source.preparationContext(0), input);
                expected = input;
                ids = referenceIds(input);
                e = envelope(input.mActor);
                encodeEquipment(input, { e, source.mStore, ids }, bytes);
            }
            PlainEquipmentFixture replacement;
            PlainEquipmentValues decoded;
            decodeEquipment(bytes, { e, replacement.mStore, ids }, decoded);
            auto restored = RestoredPlainEquipment::restore(decoded, replacement.mStore, e.mActor);
            bytes.assign(1, '!');
            decoded.mObjects.clear();
            restored.exportValues(decoded);
            require(sameValues(decoded, expected), "equipment decoded/restored values borrowed source storage");
            std::cout << "equipment codec bounds/owned lifetime cases=" << cases + 1 << '\n';
        }

        static void checkCodecAllocations()
        {
            using namespace Allocations;
            size_t failures = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                {
                    PlainEquipmentFixture f;
                    f.seedValues(actor);
                    auto& inventory = f.mInventories[actor];
                    inventory.setInvListener(&f.mListener);
                    inventory.setContListener(&f.mListener);
                    inventory.setSelectedEnchantItem(inventory.begin());
                    if (!equip)
                        inventory.equip(InventoryStore::Slot_Shirt, inventory.begin(), f.context(actor, actor));
                    f.mEvents.clear();
                    auto prepared = f.prepare(actor, equip);
                    const auto effects = prepared.result();
                    const auto* effectStorage = prepared.result().mEffects.data();
                    PlainEquipmentValues saved, output;
                    prepared.exportValues(f.preparationContext(actor), saved);
                    f.prepare(1 - actor, true).exportValues(f.preparationContext(1 - actor), output);
                    const auto outputValue = output;
                    const auto* outputStorage = output.mObjects.data();
                    const auto ids = referenceIds(saved);
                    const auto e = envelope(saved.mActor);
                    const EquipmentBindings bindings{ e, f.mStore, ids };
                    EquipmentBytes bytes;
                    encodeEquipment(saved, bindings, bytes);
                    EquipmentBytes byteOutput{ 'o', 'l', 'd' };
                    const auto byteValue = byteOutput;
                    const auto* byteStorage = byteOutput.data();
                    auto oldRestored = RestoredPlainEquipment::restore(output, f.mStore, output.mActor);
                    const auto* restoredStorage = oldRestored.mState.get();
                    const auto before = f.snapshot();
                    auto malformed = bytes;
                    putNumber(malformed, fieldAt(malformed, ESM::fourCC("SIZE")).mData, 66);
                    auto semantic = bytes;
                    putNumber(semantic, fieldAt(semantic, ESM::fourCC("FLAG")).mData, 8);
                    auto noncanonical = bytes;
                    putNumber(
                        noncanonical, fieldAt(noncanonical, ESM::fourCC("XSCL")).mData, std::bit_cast<uint32_t>(1.75f));
                    const auto chain = [&](auto& valueOutput, auto& bytesOutput, auto& restoredOutput) {
                        PlainEquipmentValues staged;
                        decodeEquipment(bytes, bindings, staged);
                        auto restored = RestoredPlainEquipment::restore(staged, f.mStore, e.mActor);
                        restored.exportValues(staged);
                        EquipmentBytes stagedBytes;
                        encodeEquipment(staged, bindings, stagedBytes);
                        // Each publication is nonthrowing after all preparation.
                        valueOutput.swap(staged);
                        bytesOutput.swap(stagedBytes);
                        restoredOutput = std::move(restored);
                    };
                    for (int operation = 0; operation < 6; ++operation)
                    {
                        const auto run = [&](auto& values, auto& encoded, auto& restored) {
                            if (operation == 0)
                                encodeEquipment(saved, bindings, encoded);
                            if (operation == 1)
                                decodeEquipment(bytes, bindings, values);
                            if (operation == 2)
                                chain(values, encoded, restored);
                            if (operation == 3)
                                decodeEquipment(malformed, bindings, values);
                            if (operation == 4)
                                decodeEquipment(semantic, bindings, values);
                            if (operation == 5)
                                decodeEquipment(noncanonical, bindings, values);
                        };
                        Trace count;
                        // Warm library internals outside observation. All RefIds
                        // already exist in caller content, including semantic IDs.
                        {
                            PlainEquipmentValues temporary;
                            EquipmentBytes encoded;
                            auto restored = RestoredPlainEquipment::restore(saved, f.mStore, e.mActor);
                            try
                            {
                                run(temporary, encoded, restored);
                            }
                            catch (const std::invalid_argument&)
                            {
                                require(operation >= 3, "unexpected codec rejection");
                            }
                        }
                        {
                            Observe observe(count);
                            PlainEquipmentValues temporary;
                            EquipmentBytes encoded;
                            std::optional<RestoredPlainEquipment> restored;
                            // optional assignment still publishes a complete owned restore.
                            try
                            {
                                run(temporary, encoded, restored);
                            }
                            catch (const std::invalid_argument&)
                            {
                                require(operation >= 3, "unexpected codec rejection");
                            }
                        }
                        if ((count.mTotal == 0 && operation != 3) || count.mOutstanding != 0
                            || count.mTrackingOverflow != 0)
                            std::cerr << "equipment codec baseline operation=" << operation
                                      << " allocations=" << count.mTotal << " outstanding=" << count.mOutstanding
                                      << " overflow=" << count.mTrackingOverflow << '\n';
                        // MSVC's exception diagnostic may use direct C allocation;
                        // this malformed preflight then makes no observed C++ allocation.
                        require((count.mTotal > 0 || operation == 3) && count.mOutstanding == 0
                                && count.mTrackingOverflow == 0,
                            "equipment codec allocation baseline leaked or missed work");
                        for (size_t fail = 1; fail <= count.mTotal; ++fail)
                        {
                            Trace trace;
                            bool failed = false;
                            {
                                Observe observe(trace, fail);
                                try
                                {
                                    run(output, byteOutput, oldRestored);
                                }
                                catch (const std::exception&)
                                {
                                    failed = true;
                                }
                            }
                            if (!failed || trace.mFailures != 1 || trace.mOutstanding != 0)
                                std::cerr << "equipment codec allocation operation=" << operation << " fail=" << fail
                                          << " rejected=" << failed << " injected=" << trace.mFailures
                                          << " outstanding=" << trace.mOutstanding << '\n';
                            require(failed && trace.mFailures == 1 && trace.mOutstanding == 0
                                    && trace.mTrackingOverflow == 0 && output.mObjects.data() == outputStorage
                                    && sameValues(output, outputValue) && byteOutput.data() == byteStorage
                                    && byteOutput == byteValue && oldRestored.mState.get() == restoredStorage
                                    && prepared.result() == effects
                                    && prepared.result().mEffects.data() == effectStorage,
                                "equipment codec allocation failure changed output storage/value or effects");
                            PlainEquipmentValues retained;
                            oldRestored.exportValues(retained);
                            require(sameValues(retained, outputValue), "codec failure altered restored values");
                            f.unchanged(before);
                            ++failures;
                        }
                    }
                    chain(output, byteOutput, oldRestored);
                    require(sameValues(output, saved) && byteOutput == bytes, "equipment codec retry changed result");
                    f.unchanged(before);
                }
            std::cout << "equipment codec allocation failures=" << failures << '\n';
        }

        static void checkFileGuards(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            size_t safe = 0, uncertain = 0, rejected = 0;
            for (size_t actor = 0; actor < 2; ++actor)
            {
                PlainEquipmentFixture f;
                f.seedValues(actor);
                for (auto& inventory : f.mInventories)
                {
                    inventory.setInvListener(&f.mListener);
                    inventory.setContListener(&f.mListener);
                    inventory.setSelectedEnchantItem(inventory.begin());
                }
                auto prepared = f.prepare(actor, true);
                const auto effects = prepared.result();
                const auto* effectStorage = prepared.result().mEffects.data();
                const auto before = f.snapshot();
                PlainEquipmentValues saved, oldValues;
                prepared.exportValues(f.preparationContext(actor), saved);
                f.prepare(1 - actor, true).exportValues(f.preparationContext(1 - actor), oldValues);
                const auto ids = referenceIds(saved);
                const auto e = envelope(saved.mActor);
                const EquipmentBindings bindings{ e, f.mStore, ids };
                auto prior = saved;
                prior.mObjects[0].mRef.mGlobalVariable += "_prior";
                EquipmentBytes priorBytes, newBytes;
                encodeEquipment(prior, bindings, priorBytes);
                encodeEquipment(saved, bindings, newBytes);
                require(priorBytes != newBytes, "file guards lost distinct prior/new bytes");
                const auto path = scratch / "committed.bin";
                const auto input = scratch / "external.bin";
                auto temporary = path;
                temporary += ".tmp";
                const auto seed = [&] {
                    EquipmentFileSink file(path);
                    FileFaults faults;
                    EquipmentBytes bytes;
                    require(file.write(prior, bindings, bytes, faults) == TestPersistenceResult::Accepted,
                        "equipment prior file setup failed");
                };
                seed();
                EquipmentBytes output{ 'o', 'l', 'd' };
                const auto outputValue = output;
                const auto* outputStorage = output.data();
                std::unique_ptr<const RestoredPlainEquipment> restored = std::make_unique<RestoredPlainEquipment>(
                    RestoredPlainEquipment::restore(oldValues, f.mStore, oldValues.mActor));
                const auto* restoredOutput = restored.get();
                const auto* restoredStorage = restored->mState.get();
                const auto unchanged = [&] {
                    require(output == outputValue && output.data() == outputStorage
                            && restored.get() == restoredOutput && restored->mState.get() == restoredStorage
                            && prepared.result() == effects && prepared.result().mEffects.data() == effectStorage,
                        "equipment file failure changed output storage/value or captured effects");
                    PlainEquipmentValues retained;
                    restored->exportValues(retained);
                    require(sameValues(retained, oldValues), "equipment file failure changed detached nodes");
                    f.unchanged(before);
                };
                EquipmentFileSink file(path);
                for (auto failure :
                    { FileFault::Create, FileFault::Write, FileFault::Flush, FileFault::Close, FileFault::Replace })
                {
                    FileFaults faults{ failure, 17 };
                    require(file.write(saved, bindings, output, faults) == TestPersistenceResult::Rejected
                            && !file.failedClosed() && equipmentFileBytes(path) == priorBytes
                            && !std::filesystem::exists(temporary),
                        "pre-replacement equipment failure changed committed bytes or poisoned sink");
                    require(failure != FileFault::Write || faults.mWrites == 1, "equipment short write seam missed");
                    unchanged();
                    ++safe;
                }
                writeEquipmentInput(temporary, priorBytes);
                FileFaults faults;
                require(file.write(saved, bindings, output, faults) == TestPersistenceResult::Rejected
                        && equipmentFileBytes(temporary) == priorBytes && equipmentFileBytes(path) == priorBytes,
                    "equipment exclusive staging touched another writer's file");
                std::filesystem::remove(temporary);
                unchanged();
                ++safe;
                for (auto failure : { FileFault::ReplaceError, FileFault::AfterReplace, FileFault::Barrier,
                         FileFault::ReadOpen, FileFault::ReadSize, FileFault::Read, FileFault::ReadEof,
                         FileFault::ReadClose })
                {
                    seed();
                    EquipmentFileSink uncertainFile(path);
                    faults = { failure, 17 };
                    require(uncertainFile.write(saved, bindings, output, faults) == TestPersistenceResult::Uncertain
                            && uncertainFile.failedClosed() && !std::filesystem::exists(temporary),
                        "uncertain equipment replacement emitted acceptance or leaked staging");
                    const auto bytes = equipmentFileBytes(path);
                    require(bytes == (failure == FileFault::ReplaceError ? priorBytes : newBytes),
                        "uncertain equipment replacement left a partial file");
                    // A poisoned adapter cannot even allocate/encode on retry.
                    faults = {};
                    Allocations::Trace trace;
                    TestPersistenceResult blocked;
                    {
                        Allocations::Observe observe(trace, 1);
                        blocked = uncertainFile.write(saved, bindings, output, faults);
                    }
                    require(blocked == TestPersistenceResult::Uncertain && trace.mTotal == 0
                            && faults.mWrites == 0 && faults.mReads == 0 && equipmentFileBytes(path) == bytes,
                        "uncertain equipment sink allowed an in-place retry");
                    unchanged();
                    std::unique_ptr<const RestoredPlainEquipment> recovered;
                    require(restartEquipmentFile(path, bindings, recovered, faults) == FileReadResult::Read,
                        "uncertain equipment file could not restart detached");
                    PlainEquipmentValues recoveredValues;
                    recovered->exportValues(recoveredValues);
                    EquipmentBytes reencoded;
                    encodeEquipment(recoveredValues, bindings, reencoded);
                    require(reencoded == bytes, "uncertain restart did not preserve complete prior/new state");
                    ++uncertain;
                }
                seed();
                for (auto failure : { FileFault::ReadOpen, FileFault::ReadSize, FileFault::Read,
                         FileFault::ReadEof, FileFault::ReadClose })
                {
                    faults = { failure, 17 };
                    require(readEquipmentFile(path, output, faults) == FileReadResult::Unavailable,
                        "equipment failed read published bytes");
                    faults = { failure, 17 };
                    require(restartEquipmentFile(path, bindings, restored, faults) == FileReadResult::Unavailable,
                        "equipment failed read published a restart");
                    unchanged();
                    ++rejected;
                }
                const auto rejectInput = [&](std::span<const char> bytes, const EquipmentBindings& expected) {
                    writeEquipmentInput(input, bytes);
                    faults = { FileFault::None, 17 };
                    bool failed = false;
                    try
                    {
                        restartEquipmentFile(input, expected, restored, faults);
                    }
                    catch (const std::invalid_argument&)
                    {
                        failed = true;
                    }
                    require(failed, "equipment file accepted malformed or mismatched input");
                    unchanged();
                    require(equipmentFileBytes(path) == priorBytes, "equipment input failure changed committed file");
                    ++rejected;
                };
                for (size_t length : { size_t{ 0 }, size_t{ 1 }, size_t{ 15 }, size_t{ 16 },
                         fieldAt(newBytes, ESM::fourCC("ACTR")).mData + 3, newBytes.size() / 2, newBytes.size() - 1 })
                    rejectInput(std::span(newBytes).first(length), bindings);
                for (int corruption = 0; corruption < 10; ++corruption)
                {
                    auto bad = newBytes;
                    switch (corruption)
                    {
                        case 0:
                            bad.push_back('!');
                            break;
                        case 1:
                            putNumber(bad, fieldAt(bad, ESM::fourCC("FVER")).mData, 4);
                            break;
                        case 2:
                            putNumber(bad, fieldAt(bad, ESM::fourCC("SIZE")).mData, 66);
                            break;
                        case 3:
                            putNumber(bad, fieldAt(bad, ESM::fourCC("LGEN")).mData, 1);
                            break;
                        case 4:
                            putNumber(bad, fieldAt(bad, ESM::fourCC("SHRT")).mData, oldValues.mActor.mIndex);
                            break;
                        case 5:
                            putNumber(bad, fieldAt(bad, ESM::fourCC("SELE")).mData + 4, 0);
                            break;
                        case 6:
                            bad[fieldAt(bad, ESM::fourCC("NAME")).mData + 1] = '!';
                            break;
                        case 7:
                            putNumber(bad, fieldAt(bad, ESM::fourCC("NAM9")).mData, 0x80000000);
                            break;
                        case 8:
                            putNumber(bad, fieldAt(bad, ESM::fourCC("FLAG")).mData, 8);
                            break;
                        case 9:
                            putNumber(bad, fieldAt(bad, ESM::fourCC("XSCL")).mData,
                                std::bit_cast<uint32_t>(1.75f));
                            break;
                    }
                    rejectInput(bad, bindings);
                }
                for (int mismatch = 0; mismatch < 5; ++mismatch)
                {
                    auto foreign = e;
                    auto foreignIds = ids;
                    ESMStore absentContent;
                    if (mismatch == 0)
                        foreign.mRuntime += "_other";
                    if (mismatch == 1)
                        foreign.mContent[0] ^= 1;
                    if (mismatch == 2)
                        foreign.mActor = oldValues.mActor;
                    if (mismatch == 3)
                        foreignIds.clear();
                    rejectInput(newBytes, { foreign, mismatch == 4 ? absentContent : f.mStore, foreignIds });
                }
                // Sparse over-bound file: both paths must reject size before even
                // the first C++ allocation or data read on the opened handle.
                writeEquipmentInput(input, {});
                std::filesystem::resize_file(input, MaxEquipmentBytes + 1);
                for (bool restart : { false, true })
                {
                    faults = {};
                    Allocations::Trace trace;
                    FileReadResult result;
                    {
                        Allocations::Observe observe(trace, 1);
                        result = restart ? restartEquipmentFile(input, bindings, restored, faults)
                                         : readEquipmentFile(input, output, faults);
                    }
                    require(result == FileReadResult::TooLarge && trace.mTotal == 0 && faults.mReads == 0,
                        "equipment oversized file allocated/read before checking size");
                    unchanged();
                    ++rejected;
                }
                std::filesystem::remove(input);
                for (const auto& unavailable : { input, scratch })
                {
                    faults = {};
                    require(readEquipmentFile(unavailable, output, faults) == FileReadResult::Unavailable,
                        "equipment read accepted absent/nonregular file");
                    faults = {};
                    require(restartEquipmentFile(unavailable, bindings, restored, faults) == FileReadResult::Unavailable,
                        "equipment restart accepted absent/nonregular file");
                    unchanged();
                    ++rejected;
                }
                require(equipmentFileBytes(path) == priorBytes, "equipment read guards changed committed bytes");
                // All safe rejections leave the original adapter usable.
                faults = {};
                require(file.write(saved, bindings, output, faults) == TestPersistenceResult::Accepted
                        && output == newBytes && equipmentFileBytes(path) == newBytes,
                    "equipment retry after safe rejection did not persist exact bytes");
                faults = {};
                require(restartEquipmentFile(path, bindings, restored, faults) == FileReadResult::Read,
                    "equipment retry after read rejection failed");
                PlainEquipmentValues retried;
                restored->exportValues(retried);
                require(sameValues(saved, retried) && prepared.result() == effects,
                    "equipment retry lost values or changed captured effects");
                f.unchanged(before);
            }
            std::cout << "equipment file safe-rejections=" << safe << " uncertain=" << uncertain
                      << " read/input-rejections=" << rejected << '\n';
        }

        static void checkFileBounds(const std::filesystem::path& scratch)
        {
            EquipmentScratch directory(scratch);
            const auto path = scratch / "equipment.bin";
            PlainEquipmentValues expected;
            EquipmentEnvelope e;
            std::vector<ESM::RefId> ids;
            EquipmentBytes committed;
            {
                PlainEquipmentFixture source;
                source.seedValues(1);
                auto prepared = source.prepare(1, true);
                prepared.exportValues(source.preparationContext(1), expected);
                e = envelope(expected.mActor);
                ids = referenceIds(expected);
                EquipmentFileSink file(path);
                FileFaults faults;
                require(file.write(expected, { e, source.mStore, ids }, committed, faults)
                        == TestPersistenceResult::Accepted,
                    "equipment lifetime fixture write failed");
            }
            PlainEquipmentFixture replacement;
            const auto before = replacement.snapshot();
            const EquipmentBindings bindings{ e, replacement.mStore, ids };
            std::unique_ptr<const RestoredPlainEquipment> restored;
            FileFaults faults;
            require(restartEquipmentFile(path, bindings, restored, faults) == FileReadResult::Read,
                "equipment restart depended on destroyed source actors/content");
            std::filesystem::remove(path);
            PlainEquipmentValues actual;
            restored->exportValues(actual);
            EquipmentBytes reencoded;
            encodeEquipment(actual, bindings, reencoded);
            require(sameValues(expected, actual) && reencoded == committed,
                "equipment restored output borrowed source/file storage");

            // Valid equipment larger than transfer's 8 MiB cap must traverse
            // write, post-replacement verification, read, decode and restore.
            auto object = expected.mObjects[0];
            object.mRef.mCount = -1;
            auto animation = object.mAnimationState.mScriptedAnims[0];
            animation.mGroup.assign(PlainEquipmentValues::MaxText, 'a');
            object.mAnimationState.mScriptedAnims.assign(PlainEquipmentValues::MaxAnimations, animation);
            expected.mObjects.assign(9, object);
            for (size_t i = 0; i < expected.mObjects.size(); ++i)
                expected.mObjects[i].mRef.mRefNum = { static_cast<uint32_t>(100 + i), -1 };
            expected.mObjects.back().mRef.mCount = 0;
            expected.mSlots[InventoryStore::Slot_Shirt] = expected.mObjects.front().mRef.mRefNum;
            expected.mSelected = expected.mObjects.back().mRef.mRefNum;
            expected.mLastGenerated = { 900, -2 };
            EquipmentFileSink file(path);
            faults = {};
            require(file.write(expected, bindings, committed, faults) == TestPersistenceResult::Accepted
                    && committed.size() > 8 * 1024 * 1024 && committed.size() <= MaxEquipmentBytes,
                "equipment file reused transfer's smaller bound");
            faults = {};
            require(restartEquipmentFile(path, bindings, restored, faults) == FileReadResult::Read,
                "large equipment file restart failed");
            restored->exportValues(actual);
            encodeEquipment(actual, bindings, reencoded);
            require(sameValues(expected, actual) && reencoded == committed,
                "large equipment file lost animations, signed/dormant values or exact counters");
            const size_t largeBytes = committed.size();
            expected.mObjects.clear();
            expected.mSlots[InventoryStore::Slot_Shirt] = {};
            expected.mSelected = {};
            faults = {};
            require(file.write(expected, bindings, committed, faults) == TestPersistenceResult::Accepted,
                "empty equipment file write failed");
            faults = {};
            require(restartEquipmentFile(path, bindings, restored, faults) == FileReadResult::Read,
                "empty equipment file restart failed");
            restored->exportValues(actual);
            require(sameValues(expected, actual), "empty equipment file lost actor or saved counter");
            replacement.unchanged(before);
            std::cout << "equipment file bounds/lifetime cases=3 large-file-bytes=" << largeBytes << '\n';
        }

        static void checkFileAllocations(const std::filesystem::path& scratch)
        {
            using namespace Allocations;
            EquipmentScratch directory(scratch);
            size_t failures = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                {
                    PlainEquipmentFixture f;
                    f.seedValues(actor);
                    auto& inventory = f.mInventories[actor];
                    inventory.setInvListener(&f.mListener);
                    inventory.setContListener(&f.mListener);
                    inventory.setSelectedEnchantItem(inventory.begin());
                    if (!equip)
                        inventory.equip(InventoryStore::Slot_Shirt, inventory.begin(), f.context(actor, actor));
                    f.mEvents.clear();
                    auto prepared = f.prepare(actor, equip);
                    const auto effects = prepared.result();
                    const auto* effectStorage = prepared.result().mEffects.data();
                    const auto before = f.snapshot();
                    PlainEquipmentValues saved, oldValues;
                    prepared.exportValues(f.preparationContext(actor), saved);
                    f.prepare(1 - actor, true).exportValues(f.preparationContext(1 - actor), oldValues);
                    const auto ids = referenceIds(saved);
                    const auto e = envelope(saved.mActor);
                    const EquipmentBindings bindings{ e, f.mStore, ids };
                    const auto path = scratch / "equipment.bin";
                    auto temporary = path;
                    temporary += ".tmp";
                    auto prior = saved;
                    prior.mObjects[0].mRef.mGlobalVariable += "_prior";
                    EquipmentBytes priorBytes, newBytes;
                    encodeEquipment(prior, bindings, priorBytes);
                    encodeEquipment(saved, bindings, newBytes);
                    const auto seed = [&] {
                        EquipmentFileSink initial(path);
                        EquipmentBytes bytes;
                        FileFaults faults;
                        require(initial.write(prior, bindings, bytes, faults) == TestPersistenceResult::Accepted,
                            "equipment allocation prior setup failed");
                    };
                    seed();
                    EquipmentFileSink file(path);
                    FileFaults faults;
                    EquipmentBytes output{ 'o', 'l', 'd' };
                    const auto outputValue = output;
                    const auto* outputStorage = output.data();
                    std::unique_ptr<const RestoredPlainEquipment> restored = std::make_unique<RestoredPlainEquipment>(
                        RestoredPlainEquipment::restore(oldValues, f.mStore, oldValues.mActor));
                    const auto* restoredOutput = restored.get();
                    const auto* restoredStorage = restored->mState.get();
                    for (int operation = 0; operation < 5; ++operation)
                    {
                        const auto run = [&](EquipmentBytes& bytes, std::unique_ptr<const RestoredPlainEquipment>& owner) {
                            if (operation == 0)
                            {
                                EquipmentFileSink construction(path);
                                return true;
                            }
                            if (operation == 1)
                                return file.write(saved, bindings, bytes, faults) == TestPersistenceResult::Accepted;
                            if (operation == 2)
                                return readEquipmentFile(path, bytes, faults) == FileReadResult::Read;
                            if (operation == 3)
                                return restartEquipmentFile(path, bindings, owner, faults) == FileReadResult::Read;
                            // Stage re-export/re-encoding too, then publish both
                            // complete owned outputs without a fallible step.
                            std::unique_ptr<const RestoredPlainEquipment> staged;
                            if (restartEquipmentFile(path, bindings, staged, faults) != FileReadResult::Read)
                                return false;
                            PlainEquipmentValues values;
                            staged->exportValues(values);
                            EquipmentBytes encoded;
                            encodeEquipment(values, bindings, encoded);
                            bytes.swap(encoded);
                            owner = std::move(staged);
                            return true;
                        };
                        {
                            EquipmentBytes bytes;
                            std::unique_ptr<const RestoredPlainEquipment> owner;
                            faults = {};
                            require(run(bytes, owner), "equipment file allocation warmup failed");
                        }
                        seed();
                        Trace count;
                        bool accepted = false;
                        faults = {};
                        {
                            Observe observe(count);
                            EquipmentBytes bytes;
                            std::unique_ptr<const RestoredPlainEquipment> owner;
                            accepted = run(bytes, owner);
                        }
                        require(accepted && count.mTotal > 0 && count.mOutstanding == 0 && count.mTrackingOverflow == 0,
                            "equipment file allocation baseline missed work or leaked");
                        seed();
                        for (size_t fail = 1; fail <= count.mTotal; ++fail)
                        {
                            Trace trace;
                            bool failed = false;
                            accepted = false;
                            faults = {};
                            {
                                Observe observe(trace, fail);
                                try
                                {
                                    accepted = run(output, restored);
                                }
                                catch (const std::exception&)
                                {
                                    failed = true;
                                }
                            }
                            if (!failed || accepted || trace.mFailures != 1 || trace.mOutstanding != 0)
                                std::cerr << "equipment file allocation operation=" << operation << " fail=" << fail
                                          << " rejected=" << failed << " accepted=" << accepted
                                          << " injected=" << trace.mFailures << " outstanding=" << trace.mOutstanding << '\n';
                            require(failed && !accepted && trace.mFailures == 1 && trace.mOutstanding == 0
                                    && trace.mTrackingOverflow == 0 && faults.mWrites == 0 && !file.failedClosed()
                                    && output == outputValue && output.data() == outputStorage
                                    && restored.get() == restoredOutput && restored->mState.get() == restoredStorage
                                    && equipmentFileBytes(path) == priorBytes && !std::filesystem::exists(temporary)
                                    && prepared.result() == effects && prepared.result().mEffects.data() == effectStorage,
                                "equipment file allocation failure changed prior bytes/output/effects");
                            PlainEquipmentValues retained;
                            restored->exportValues(retained);
                            require(sameValues(retained, oldValues), "equipment allocation failure changed owned nodes");
                            f.unchanged(before);
                            ++failures;
                        }
                        // Fail just beyond the measured operation: success must
                        // neither allocate after replacement nor grow on retry.
                        Trace retry;
                        faults = {};
                        {
                            Observe observe(retry, count.mTotal + 1);
                            EquipmentBytes bytes;
                            std::unique_ptr<const RestoredPlainEquipment> owner;
                            accepted = run(bytes, owner);
                        }
                        require(accepted && retry.mFailures == 0 && retry.mTotal == count.mTotal
                                && retry.mOutstanding == 0 && retry.mTrackingOverflow == 0
                                && equipmentFileBytes(path) == (operation == 1 ? newBytes : priorBytes),
                            "equipment file deterministic retry failed or leaked");
                        seed();
                    }
                    require(prepared.result() == effects, "equipment file allocation checks changed effect intents");
                    f.unchanged(before);
                }
            std::cout << "equipment file allocation failures=" << failures << " remaining-after-cleanup=0\n";
        }

        static void checkValueGuards()
        {
            size_t rejected = 0;
            for (size_t actor = 0; actor < 2; ++actor)
            {
                PlainEquipmentFixture f;
                f.seedValues(actor);
                auto prepared = f.prepare(actor, true);
                PlainEquipmentValues good, output;
                prepared.exportValues(f.preparationContext(actor), good);
                f.prepare(1 - actor, true).exportValues(f.preparationContext(1 - actor), output);
                auto restored = RestoredPlainEquipment::restore(output, f.mStore, output.mActor);
                const auto* restoredStorage = restored.mState.get();
                const auto* outputStorage = output.mObjects.data();
                const auto outputValue = output;
                const auto result = prepared.result();
                const auto* effects = prepared.result().mEffects.data();
                const auto before = f.snapshot();
                for (int test = 0; test < 40; ++test)
                {
                    auto bad = good;
                    auto& object = bad.mObjects[0];
                    auto& ref = object.mRef;
                    const auto nan = std::numeric_limits<float>::quiet_NaN();
                    switch (test)
                    {
                        case 0:
                            bad.mActor = output.mActor;
                            break;
                        case 1:
                            bad.mActor = {};
                            break;
                        case 2:
                            bad.mObjects.resize(PlainEquipmentValues::MaxItems + 1);
                            break;
                        case 3:
                            bad.mLastGenerated.mContentFile = 0;
                            break;
                        case 4:
                            bad.mLastGenerated = {};
                            break;
                        case 5:
                            --bad.mLastGenerated.mIndex;
                            break;
                        case 6:
                            ref.mRefNum = {};
                            break;
                        case 7:
                            ref.mRefNum = bad.mActor;
                            break;
                        case 8:
                            ref.mRefNum = bad.mObjects[1].mRef.mRefNum;
                            break;
                        case 9:
                            ref.mRefID = {};
                            break;
                        case 10:
                            ref.mRefID = ESM::RefId::stringRefId("missing_shirt");
                            break;
                        case 11:
                            ref.mRefID = ESM::RefId::stringRefId("equipment_actor");
                            break;
                        case 12:
                            ref.mGlobalVariable.assign(PlainEquipmentValues::MaxText + 1, 'x');
                            break;
                        case 13:
                            ref.mDestCell = std::string("bad\0cell", 8);
                            break;
                        case 14:
                            ref.mScale = nan;
                            break;
                        case 15:
                            ref.mScale = 0;
                            break;
                        case 16:
                            ref.mChargeInt = -2;
                            break;
                        case 17:
                            ref.mChargeIntRemainder = nan;
                            break;
                        case 18:
                            ref.mEnchantmentCharge = -2;
                            break;
                        case 19:
                            ref.mPos.rot[2] = nan;
                            break;
                        case 20:
                            ref.mDoorDest.pos[1] = nan;
                            break;
                        case 21:
                            ref.mCount = std::numeric_limits<int>::min();
                            break;
                        case 22:
                            ref.mCount = std::numeric_limits<int>::max();
                            break;
                        case 23:
                            ref.mCount = 0;
                            break;
                        case 24:
                            ref.mCount = -2;
                            break;
                        case 25:
                            bad.mSlots[InventoryStore::Slot_Shirt] = output.mObjects[0].mRef.mRefNum;
                            break;
                        case 26:
                            bad.mSelected = output.mObjects[0].mRef.mRefNum;
                            break;
                        case 27:
                            object.mVersion = ESM::DefaultFormatVersion + 1;
                            break;
                        case 28:
                            object.mActorIdConverter = reinterpret_cast<ESM::ActorIdConverter*>(&f);
                            break;
                        case 29:
                            object.mHasCustomState = true;
                            break;
                        case 30:
                            object.mHasLocals = 1;
                            break;
                        case 31:
                            object.mLocals.mVariables.emplace_back();
                            break;
                        case 32:
                            object.mLuaScripts.mScripts.emplace_back();
                            break;
                        case 33:
                            object.mEnabled = 2;
                            break;
                        case 34:
                            object.mFlags = 8;
                            break;
                        case 35:
                            object.mPosition.rot[0] = nan;
                            break;
                        case 36:
                            object.mAnimationState.mScriptedAnims.resize(PlainEquipmentValues::MaxAnimations + 1);
                            break;
                        case 37:
                            object.mAnimationState.mScriptedAnims[0].mGroup.clear();
                            break;
                        case 38:
                            object.mAnimationState.mScriptedAnims[0].mGroup.assign(
                                PlainEquipmentValues::MaxText + 1, 'x');
                            break;
                        case 39:
                            object.mAnimationState.mScriptedAnims[0].mTime = nan;
                            break;
                    }
                    bool failed = false;
                    try
                    {
                        restored = RestoredPlainEquipment::restore(bad, f.mStore, good.mActor);
                    }
                    catch (const std::invalid_argument&)
                    {
                        failed = true;
                    }
                    if (!failed)
                        std::cerr << "accepted malformed equipment case=" << test << '\n';
                    require(failed && restored.mState.get() == restoredStorage,
                        "malformed equipment restore changed prior storage");
                    PlainEquipmentValues retained;
                    restored.exportValues(retained);
                    require(sameValues(retained, outputValue) && output.mObjects.data() == outputStorage
                            && sameValues(output, outputValue) && prepared.result() == result
                            && prepared.result().mEffects.data() == effects,
                        "malformed equipment restore changed prior values or captured effects");
                    f.unchanged(before);
                    ++rejected;
                }
                // Content constraints are checked at restore, not trusted from IDs.
                auto* base = const_cast<ESM::Clothing*>(f.mItems[actor].get<ESM::Clothing>()->mBase);
                for (int test = 0; test < 3; ++test)
                {
                    if (test == 0)
                        base->mScript = ESM::RefId::stringRefId("unsupported_script");
                    if (test == 1)
                        base->mEnchant = ESM::RefId::stringRefId("unsupported_enchantment");
                    if (test == 2)
                        base->mData.mType = ESM::Clothing::Robe;
                    f.reject([&] { restored = RestoredPlainEquipment::restore(good, f.mStore, good.mActor); },
                        "plain shirt content");
                    require(restored.mState.get() == restoredStorage, "bad equipment content replaced output");
                    base->mScript = {};
                    base->mEnchant = {};
                    base->mData.mType = ESM::Clothing::Shirt;
                    ++rejected;
                }
                f.reject([&] { prepared.exportValues(f.preparationContext(1 - actor), output); }, "context/service");
                require(sameValues(output, outputValue) && output.mObjects.data() == outputStorage,
                    "foreign equipment export context replaced output");
                ++rejected;

                // Invalid-input diagnostics may themselves fail to allocate.
                auto bad = good;
                bad.mSelected = output.mActor;
                Allocations::Trace trace;
                bool failed = false;
                {
                    Allocations::Observe observe(trace, 1);
                    try
                    {
                        restored = RestoredPlainEquipment::restore(bad, f.mStore, good.mActor);
                    }
                    catch (const std::bad_alloc&)
                    {
                        failed = true;
                    }
                    catch (const std::invalid_argument&)
                    {
                        failed = true;
                    }
                }
                require(failed && trace.mOutstanding == 0 && restored.mState.get() == restoredStorage,
                    "equipment restore diagnostic allocation changed output or leaked");
                PlainEquipmentValues retained;
                restored.exportValues(retained);
                require(sameValues(retained, outputValue) && prepared.result() == result,
                    "equipment restore rejection changed output or effects");
                f.unchanged(before);
                ++rejected;

                // Preparation can retain runtime-only state, but export must
                // explicitly reject it when stock semantic serializers omit it.
                f.mItems[actor].getRefData().mPhysicsPostponed = true;
                auto postponed = f.prepare(actor, true);
                const auto postponedResult = postponed.result();
                f.reject([&] { postponed.exportValues(f.preparationContext(actor), output); }, "runtime state");
                require(output.mObjects.data() == outputStorage && sameValues(output, outputValue)
                        && postponed.result() == postponedResult,
                    "unsupported equipment export changed output or captured effects");
                ++rejected;

                auto moved = std::move(prepared);
                f.reject([&] { prepared.exportValues(f.preparationContext(actor), output); }, "was moved");
                auto movedRestored = std::move(restored);
                f.reject([&] { restored.exportValues(output); }, "was moved");
                require(output.mObjects.data() == outputStorage && sameValues(output, outputValue)
                        && moved.result() == result,
                    "moved equipment export changed prior values or effects");
                rejected += 2;
            }
            std::cout << "equipment value rejection guards=" << rejected << '\n';
        }

        static void checkValueAllocations()
        {
            using namespace Allocations;
            size_t failures = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                {
                    PlainEquipmentFixture f;
                    f.seedValues(actor);
                    auto& inventory = f.mInventories[actor];
                    inventory.setInvListener(&f.mListener);
                    inventory.setContListener(&f.mListener);
                    inventory.setSelectedEnchantItem(inventory.begin());
                    if (!equip)
                        inventory.equip(InventoryStore::Slot_Shirt, inventory.begin(), f.context(actor, actor));
                    f.mEvents.clear();
                    auto prepared = f.prepare(actor, equip);
                    const auto result = prepared.result();
                    const auto* effects = prepared.result().mEffects.data();
                    const auto ctx = f.preparationContext(actor);
                    PlainEquipmentValues saved, output;
                    prepared.exportValues(ctx, saved);
                    f.prepare(1 - actor, true).exportValues(f.preparationContext(1 - actor), output);
                    const auto outputValue = output;
                    const auto* outputStorage = output.mObjects.data();
                    auto restored = RestoredPlainEquipment::restore(saved, f.mStore, saved.mActor);
                    auto oldRestored = RestoredPlainEquipment::restore(output, f.mStore, output.mActor);
                    const auto* oldStorage = oldRestored.mState.get();
                    const auto before = f.snapshot();
                    for (int operation = 0; operation < 3; ++operation)
                    {
                        Trace count;
                        {
                            Observe observe(count);
                            PlainEquipmentValues temporary;
                            if (operation == 0)
                                prepared.exportValues(ctx, temporary);
                            if (operation == 1)
                            {
                                auto temporaryRestore = RestoredPlainEquipment::restore(saved, f.mStore, saved.mActor);
                            }
                            if (operation == 2)
                                restored.exportValues(temporary);
                        }
                        if (count.mTotal == 0 || count.mOutstanding != 0 || count.mTrackingOverflow != 0)
                            std::cerr << "equipment value baseline operation=" << operation
                                      << " allocations=" << count.mTotal << " outstanding=" << count.mOutstanding
                                      << '\n';
                        require(count.mTotal > 0 && count.mOutstanding == 0 && count.mTrackingOverflow == 0,
                            "equipment value allocation baseline leaked or did not observe work");
                        for (size_t fail = 1; fail <= count.mTotal; ++fail)
                        {
                            Trace trace;
                            bool failed = false;
                            {
                                Observe observe(trace, fail);
                                try
                                {
                                    if (operation == 0)
                                        prepared.exportValues(ctx, output);
                                    if (operation == 1)
                                        oldRestored = RestoredPlainEquipment::restore(saved, f.mStore, saved.mActor);
                                    if (operation == 2)
                                        restored.exportValues(output);
                                }
                                catch (const std::bad_alloc&)
                                {
                                    failed = true;
                                }
                            }
                            require(failed && trace.mFailures == 1 && trace.mOutstanding == 0
                                    && trace.mTrackingOverflow == 0 && output.mObjects.data() == outputStorage
                                    && sameValues(output, outputValue) && oldRestored.mState.get() == oldStorage,
                                "equipment value allocation failure leaked or changed prior output storage/value");
                            PlainEquipmentValues retained;
                            oldRestored.exportValues(retained);
                            require(sameValues(retained, outputValue) && prepared.result() == result
                                    && prepared.result().mEffects.data() == effects,
                                "equipment value allocation failure changed restored values or captured effects");
                            f.unchanged(before);
                            ++failures;
                        }
                    }
                    PlainEquipmentValues recovered;
                    prepared.exportValues(ctx, recovered);
                    require(sameValues(recovered, saved), "equipment export retry changed values");
                    auto retry = RestoredPlainEquipment::restore(recovered, f.mStore, saved.mActor);
                    retry.exportValues(recovered);
                    require(sameValues(recovered, saved), "equipment restore retry changed values");
                    f.unchanged(before);
                }
            std::cout << "equipment value allocation failures=" << failures << '\n';
        }

        template <class F>
        void reject(F&& operation, std::string_view diagnostic)
        {
            const auto before = snapshot();
            bool rejected = false;
            try
            {
                operation();
            }
            catch (const std::exception& error)
            {
                rejected = std::string_view(error.what()).find(diagnostic) != std::string_view::npos;
                if (!rejected)
                    std::cerr << "unexpected rejection: " << error.what() << '\n';
            }
            require(rejected, "equipment invalid operation did not reject with expected diagnostic");
            unchanged(before);
        }

        static void checkGuards()
        {
            size_t rejected = 0;
            for (size_t actor = 0; actor < 2; ++actor)
            {
                for (int test = 0; test < 25; ++test)
                {
                    PlainEquipmentFixture f;
                    const auto ctx = f.preparationContext(actor);
                    const auto& store = f.mInventories[actor];
                    const ContainerStoreResolution resolution(store, ctx.mActor);
                    const auto identity = f.mItems[actor].getCellRef().getRefNum();
                    auto output = f.prepare(1 - actor, true);
                    const auto* storage = &output.result();
                    const auto value = output.result();
                    auto requestItem = ConstPtr(f.mItems[actor]);
                    auto requestContext = ctx;
                    auto expected = identity;
                    size_t revision = f.mWorld.getPtrRegistryRevision();
                    std::string_view message;
                    switch (test)
                    {
                        case 0:
                            requestItem = f.mItems[1 - actor];
                            message = "owner/identity";
                            break;
                        case 1:
                            requestItem.mContainerStore = &f.mInventories[1 - actor];
                            message = "registry";
                            break;
                        case 2:
                            expected = {};
                            message = "owner/identity";
                            break;
                        case 3:
                            --revision;
                            message = "revision";
                            break;
                        case 4:
                            requestContext.mPlayer = f.mActors[1 - actor]->getPtr();
                            message = "actor/player";
                            break;
                        case 5:
                            requestContext.mActor = f.mActors[1 - actor]->getPtr();
                            message = "actor/player";
                            break;
                        case 6:
                            f.mItems[actor].getCellRef() = f.mItems[actor].getCellRef().copyWithCount(0);
                            message = "stale, dormant";
                            break;
                        case 7:
                            f.mItems[actor].getCellRef().setCount(std::numeric_limits<int>::min());
                            message = "plain non-scripted";
                            break;
                        case 8:
                            const_cast<ESM::Clothing*>(f.mItems[actor].get<ESM::Clothing>()->mBase)->mEnchant
                                = ESM::RefId::stringRefId("unsupported_enchantment");
                            message = "plain non-scripted";
                            break;
                        case 9:
                            const_cast<ESM::Clothing*>(f.mItems[actor].get<ESM::Clothing>()->mBase)->mScript
                                = ESM::RefId::stringRefId("unsupported_script");
                            message = "plain non-scripted";
                            break;
                        case 10:
                            const_cast<ESM::Clothing*>(f.mItems[actor].get<ESM::Clothing>()->mBase)->mData.mType
                                = ESM::Clothing::Robe;
                            message = "plain non-scripted";
                            break;
                        case 11:
                            f.mItems[actor].getRefData().setDeletedByContentFile(true);
                            message = "plain non-scripted";
                            break;
                        case 12:
                            f.mInventories[actor].mSlots[InventoryStore::Slot_Shirt]
                                = f.mInventories[1 - actor].begin();
                            message = "iterator";
                            break;
                        case 13:
                            f.mInventories[actor].mSelectedEnchantItem = f.mInventories[1 - actor].end();
                            message = "iterator";
                            break;
                        case 14:
                            f.mInventories[actor].mSlots[InventoryStore::Slot_Robe] = f.mInventories[actor].begin();
                            message = "only the shirt";
                            break;
                        case 15:
                            f.mInventories[actor].mUpdatesEnabled = false;
                            message = "updates";
                            break;
                        case 16:
                            f.mInventories[actor].mResolved = false;
                            message = "resolved inventory";
                            break;
                        case 17:
                            f.mInventories[actor].mLists.mClothes.mList.erase(
                                f.mInventories[actor].mLists.mClothes.mList.begin());
                            revision = f.mWorld.getPtrRegistryRevision();
                            message = "reference lifetime";
                            break;
                        case 18:
                            f.mItems[actor].getCellRef().setRefNum(f.mItems[1 - actor].getCellRef().getRefNum());
                            message = "registry";
                            break;
                        case 19:
                            f.mWorld.setLastGeneratedRefNum(
                                { std::numeric_limits<uint32_t>::max(), std::numeric_limits<int32_t>::min() });
                            message = "counter exhausted";
                            break;
                        case 20:
                            f.mWorld.setLastGeneratedRefNum({ identity.mIndex - 1, identity.mContentFile });
                            message = "identity collision";
                            break;
                        case 21:
                        {
                            auto& inventory = f.mInventories[actor];
                            while (inventory.mLists.mClothes.mList.size() <= PreparedPlainEquipment::MaxItems)
                            {
                                const Ptr extra = *inventory.addNewStack(f.mItems[actor], 1);
                                extra.getCellRef().unsetRefNum();
                                f.mWorld.registerPtr(extra);
                            }
                            revision = f.mWorld.getPtrRegistryRevision();
                            message = "bounded plain clothing";
                            break;
                        }
                        case 22:
                        {
                            auto& inventory = f.mInventories[actor];
                            const Ptr extra = *inventory.addNewStack(f.mItems[actor], std::numeric_limits<int>::max());
                            extra.getCellRef().unsetRefNum();
                            f.mWorld.registerPtr(extra);
                            revision = f.mWorld.getPtrRegistryRevision();
                            message = "count bound";
                            break;
                        }
                        case 23:
                            f.mItems[actor].getRefData().getLocals().mShorts.push_back(1);
                            message = "plain non-scripted";
                            break;
                        case 24:
                            f.mInventories[actor].mSlots[InventoryStore::Slot_Shirt] = f.mInventories[actor].begin();
                            message = "must contain one";
                            break;
                    }
                    f.reject(
                        [&] {
                            output = PreparedPlainEquipment::prepare(
                                resolution, requestItem, expected, revision, true, requestContext);
                        },
                        message);
                    require(&output.result() == storage && output.result() == value,
                        "equipment rejection replaced prior owned output storage/value");
                    ++rejected;
                }
                for (int test = 0; test < 12; ++test)
                {
                    PlainEquipmentFixture f;
                    const auto ctx = f.preparationContext(actor);
                    auto prepared = f.prepare(actor, true);
                    const auto value = prepared.result();
                    PlainEquipmentValues exported;
                    prepared.exportValues(ctx, exported);
                    const auto exportedValue = exported;
                    const auto* exportedStorage = exported.mObjects.data();
                    auto& store = f.mInventories[actor];
                    std::string_view message;
                    switch (test)
                    {
                        case 0:
                            f.mItems[actor].getCellRef().setCount(7);
                            message = "values";
                            break;
                        case 1:
                            f.mItems[actor].getCellRef().setSoul(ESM::RefId::stringRefId("changed_soul"));
                            message = "values";
                            break;
                        case 2:
                            f.mItems[actor].getRefData().disable();
                            message = "values";
                            break;
                        case 3:
                            store.mSlots[InventoryStore::Slot_Shirt] = f.mInventories[1 - actor].begin();
                            message = "iterator";
                            break;
                        case 4:
                            store.mSelectedEnchantItem = f.mInventories[1 - actor].end();
                            message = "iterator";
                            break;
                        case 5:
                            store.setInvListener(&f.mListener);
                            message = "source state";
                            break;
                        case 6:
                            store.setContListener(&f.mListener);
                            message = "source state";
                            break;
                        case 7:
                            store = InventoryStore();
                            message = "storage";
                            break;
                        case 8:
                            f.mActors[actor].reset();
                            message = "reference lifetime";
                            break;
                        case 9:
                            store.mLists.mClothes.mList.clear();
                            message = "source state";
                            break;
                        case 10:
                        {
                            auto& node = store.mLists.mClothes.mList.front();
                            const auto base = node.mBase;
                            const auto ref = node.mRef;
                            std::destroy_at(&node);
                            std::construct_at(&node, ESM::makeBlankCellRef(), base);
                            node.mRef = ref;
                            Ptr replacement(&node, nullptr);
                            replacement.mContainerStore = &store;
                            f.mWorld.registerPtr(replacement);
                            message = "source state";
                            break;
                        }
                        case 11:
                            f.mWorld.setLastGeneratedRefNum({ 99, -3 });
                            message = "source state";
                            break;
                    }
                    f.reject([&] { prepared.validate(ctx); }, message);
                    f.reject([&] { prepared.exportValues(ctx, exported); }, message);
                    require(exported.mObjects.data() == exportedStorage && sameValues(exported, exportedValue),
                        "stale equipment export changed prior output storage/value");
                    require(prepared.result() == value, "stale validation changed owned equipment result");
                    ++rejected;
                }
                PlainEquipmentFixture f;
                const auto ctx = f.preparationContext(actor);
                std::optional<InventoryStore> temporary(std::in_place);
                const ContainerStoreResolution dead(*temporary, ctx.mActor);
                temporary.reset();
                temporary.emplace(); // Same address, different lifetime.
                f.reject(
                    [&] {
                        PreparedPlainEquipment::prepare(dead, f.mItems[actor], f.mItems[actor].getCellRef().getRefNum(),
                            f.mWorld.getPtrRegistryRevision(), true, ctx);
                    },
                    "inventory lifetime");
                std::optional<LocalScripts> scripts(std::in_place, f.mStore);
                const PlainEquipmentContext serviceContext{ f.mStore, f.mWorld, *scripts, ctx.mActor, ctx.mPlayer };
                auto prepared = PreparedPlainEquipment::prepare(
                    ContainerStoreResolution(f.mInventories[actor], ctx.mActor), f.mItems[actor],
                    f.mItems[actor].getCellRef().getRefNum(), f.mWorld.getPtrRegistryRevision(), true, serviceContext);
                scripts.reset();
                scripts.emplace(f.mStore);
                f.reject([&] { prepared.validate(serviceContext); }, "context/service");
                rejected += 2;

                struct CloneTrap : CustomData
                {
                    int& mCalls;
                    explicit CloneTrap(int& calls)
                        : mCalls(calls)
                    {
                    }
                    std::unique_ptr<CustomData> clone() const override
                    {
                        ++mCalls;
                        throw std::runtime_error("live custom data clone invoked");
                    }
                };
                int cloneCalls = 0;
                auto& itemData = f.mItems[actor].getRefData();
                // Set/clear once to establish stock change tracking before snapshot.
                itemData.setCustomData(nullptr);
                const auto beforeCustom = f.snapshot();
                itemData.setCustomData(std::make_unique<CloneTrap>(cloneCalls));
                auto* custom = itemData.getCustomData();
                bool customRejected = false;
                try
                {
                    f.prepare(actor, true);
                }
                catch (const std::invalid_argument&)
                {
                    customRejected = true;
                }
                require(customRejected && cloneCalls == 0 && itemData.getCustomData() == custom,
                    "equipment preparation cloned or mutated unsupported live custom state");
                itemData.setCustomData(nullptr);
                f.unchanged(beforeCustom);
                ++rejected;

                auto oldOutput = f.prepare(actor, true);
                const auto* oldStorage = &oldOutput.result();
                const auto oldValue = oldOutput.result();
                const auto diagnosticBefore = f.snapshot();
                Allocations::Trace diagnosticTrace;
                bool allocationRejected = false;
                {
                    Allocations::Observe observe(diagnosticTrace, 1);
                    try
                    {
                        oldOutput = PreparedPlainEquipment::prepare(
                            ContainerStoreResolution(f.mInventories[actor], ctx.mActor), f.mItems[actor], {},
                            f.mWorld.getPtrRegistryRevision(), true, ctx);
                    }
                    catch (const std::bad_alloc&)
                    {
                        allocationRejected = true;
                    }
                    catch (const std::invalid_argument&)
                    {
                        // MSVC may allocate exception diagnostics outside the
                        // overridden C++ allocator. Rejection must still be atomic.
                        allocationRejected = true;
                    }
                }
                require(allocationRejected && diagnosticTrace.mFailures <= 1 && diagnosticTrace.mOutstanding == 0
                        && &oldOutput.result() == oldStorage && oldOutput.result() == oldValue,
                    "equipment rejection diagnostic allocation changed output or leaked");
                f.unchanged(diagnosticBefore);
                ++rejected;
            }
            std::cout << "equipment rejection guards=" << rejected << '\n';
        }

        static void checkAllocations()
        {
            using namespace Allocations;
            size_t failures = 0;
            for (size_t actor = 0; actor < 2; ++actor)
                for (bool equip : { true, false })
                {
                    PlainEquipmentFixture f;
                    if (!equip)
                    {
                        f.mInventories[actor].equip(
                            InventoryStore::Slot_Shirt, f.mInventories[actor].begin(), f.context(actor, actor));
                        f.mEvents.clear();
                    }
                    f.mInventories[actor].setInvListener(&f.mListener);
                    f.mInventories[actor].setContListener(&f.mListener);
                    const auto ctx = f.preparationContext(actor);
                    const ContainerStoreResolution resolution(f.mInventories[actor], ctx.mActor);
                    const auto identity = f.mItems[actor].getCellRef().getRefNum();
                    const auto revision = f.mWorld.getPtrRegistryRevision();
                    auto output = f.prepare(1 - actor, true);
                    const auto* outputStorage = &output.result();
                    const auto outputValue = output.result();
                    const auto before = f.snapshot();
                    auto operation = [&] {
                        return PreparedPlainEquipment::prepare(
                            resolution, f.mItems[actor], identity, revision, equip, ctx);
                    };
                    Trace baseline;
                    {
                        Observe observe(baseline);
                        InPhase phase(Phase::Preparation);
                        auto result = operation();
                        result.validate(ctx);
                    }
                    require(baseline.mTotal > 0 && baseline.mOutstanding == 0 && baseline.mTrackingOverflow == 0,
                        "equipment allocation baseline leaked or did not observe work");
                    f.unchanged(before);
                    // Include preparation, final witness validation and result copy.
                    Trace count;
                    {
                        Observe observe(count);
                        auto prepared = operation();
                        auto owned = prepared.result();
                    }
                    for (size_t fail = 1; fail <= count.mTotal; ++fail)
                    {
                        Trace trace;
                        bool rejected = false;
                        {
                            Observe observe(trace, fail);
                            try
                            {
                                auto prepared = operation();
                                auto owned = prepared.result();
                                output = std::move(prepared);
                            }
                            catch (const std::bad_alloc&)
                            {
                                rejected = true;
                            }
                        }
                        require(
                            rejected && trace.mFailures == 1 && trace.mOutstanding == 0 && trace.mTrackingOverflow == 0,
                            "equipment failed preparation/result allocation leaked or escaped rejection");
                        require(&output.result() == outputStorage && output.result() == outputValue,
                            "equipment failed allocation changed prior output storage/value");
                        f.unchanged(before);
                        ++failures;
                    }
                    auto prepared = operation();
                    Trace validationCount;
                    {
                        Observe observe(validationCount);
                        prepared.validate(ctx);
                    }
                    for (size_t fail = 1; fail <= validationCount.mTotal; ++fail)
                    {
                        Trace trace;
                        bool rejected = false;
                        {
                            Observe observe(trace, fail);
                            try
                            {
                                prepared.validate(ctx);
                            }
                            catch (const std::bad_alloc&)
                            {
                                rejected = true;
                            }
                        }
                        require(rejected && trace.mFailures == 1 && trace.mOutstanding == 0,
                            "equipment failed validation allocation leaked or escaped rejection");
                        f.unchanged(before);
                        ++failures;
                    }
                    prepared.validate(ctx);
                    const auto recovered = operation().result();
                    require(recovered == prepared.result(), "equipment fresh recovery changed deterministic proposal");
                }
            std::cout << "equipment allocation failures=" << failures << '\n';
        }

        void checkPreparation()
        {
            using Kind = PlainEquipmentResult::EffectKind;
            for (size_t i = 0; i < 2; ++i)
            {
                const auto registry = mWorld.snapshotPtrRegistry();
                const auto scripts = mScripts.snapshot();
                const auto count = mItems[i].getCellRef().getCount(false);
                auto prepared = prepare(i, true);
                prepared.validate(preparationContext(i));
                const auto result = prepared.result();
                require(result.mActor == mActors[i]->getPtr().getCellRef().getRefNum()
                        && result.mSlots[InventoryStore::Slot_Shirt] == mItems[i].getCellRef().getRefNum() && result.mItems.size() == 2
                        && result.mItems[0].mCount == (count > 0 ? 1 : -1)
                        && result.mItems[1].mCount == ContainerStore::subtractItems(count, 1)
                        && result.mEffects.size() == 4 && result.mEffects[0].mKind == Kind::RegisterSplit
                        && result.mEffects[1].mKind == Kind::InventoryUpdated
                        && result.mEffects[2].mKind == Kind::InventoryUpdated
                        && result.mEffects[3].mKind == Kind::EquipmentChanged
                        && mWorld.snapshotPtrRegistry() == registry && mScripts.snapshot() == scripts
                        && mItems[i].getCellRef().getCount(false) == count && mEvents.empty(),
                    "equipment preparation changed live state or lost owned result/effects");
                auto moved = std::move(prepared);
                moved.validate(preparationContext(i));
                require(moved.result() == result, "equipment preparation move lost values");

                // Separate stock mutation on the disposable fixture, never installing
                // the prepared object. Compare its resulting split identities/counts.
                auto& inventory = mInventories[i];
                inventory.equip(InventoryStore::Slot_Shirt, inventory.begin(), context(i, i));
                require(std::next(inventory.begin())->getCellRef().getRefNum() == result.mItems[1].mIdentity
                        && mWorld.getLastGeneratedRefNum() == result.mLastGenerated,
                    "equipment proposal differs from stock identity generation");
                mEvents.clear();
                const auto equippedRegistry = mWorld.snapshotPtrRegistry();
                auto unequip = prepare(i, false);
                unequip.validate(preparationContext(i));
                require(!unequip.result().mSlots[InventoryStore::Slot_Shirt].isSet() && unequip.result().mItems.size() == 2
                        && unequip.result().mItems[0].mCount == 0 && unequip.result().mItems[1].mCount == count
                        && unequip.result().mEffects.size() == 2
                        && unequip.result().mEffects[0].mKind == Kind::DeleteStackScript
                        && unequip.result().mEffects[1].mKind == Kind::EquipmentChanged
                        && inventory.getSlot(InventoryStore::Slot_Shirt)->getCellRef().getCount() == 1
                        && mWorld.snapshotPtrRegistry() == equippedRegistry && mEvents.empty(),
                    "equipment unequip preparation changed live state or lost restack intents");
            }
            for (size_t actor = 0; actor < 2; ++actor)
            {
                for (bool single : { true, false })
                {
                    PlainEquipmentFixture f;
                    auto& store = f.mInventories[actor];
                    if (single)
                        f.mItems[actor].getCellRef().setCount(actor == 0 ? 1 : -1);
                    f.mItems[actor].getRefData().setBaseNode(new SceneUtil::PositionAttitudeTransform);
                    f.mItems[actor].getRefData().activate();
                    store.setInvListener(&f.mListener);
                    store.setContListener(&f.mListener);
                    store.setSelectedEnchantItem(store.begin());
                    const auto before = f.snapshot();
                    const auto equipped = f.prepare(actor, true);
                    f.unchanged(before);
                    require(equipped.result().mSelected == f.mItems[actor].getCellRef().getRefNum()
                            && equipped.result().mItems.size() == (single ? 1 : 2)
                            && equipped.result().mEffects.size() == (single ? 1 : 5),
                        "equipment single/split or retained selection/effect intent mismatch");
                    store.equip(InventoryStore::Slot_Shirt, store.begin(), f.context(actor, actor));
                    f.mEvents.clear();
                    if (!single)
                        std::next(store.begin())->getCellRef().setSoul(ESM::RefId::stringRefId("incompatible_soul"));
                    const auto unequipBefore = f.snapshot();
                    auto unequipped = f.prepare(actor, false);
                    require(!unequipped.result().mSlots[InventoryStore::Slot_Shirt].isSet() && !unequipped.result().mSelected.isSet()
                            && unequipped.result().mItems[0].mCount == (actor == 0 ? 1 : -1)
                            && unequipped.result().mEffects.size() == 1,
                        "equipment no-restack selection cleanup/effects mismatch");
                    f.unchanged(unequipBefore);
                    f.reject([&] { f.prepare(actor, true); }, "already in requested state");
                }
                // Replace a different shirt through the same stock slot mechanics.
                PlainEquipmentFixture f;
                auto& store = f.mInventories[actor];
                store.equip(InventoryStore::Slot_Shirt, store.begin(), f.context(actor, actor));
                auto shirt = *f.mItems[actor].get<ESM::Clothing>()->mBase;
                shirt.mId = ESM::RefId::stringRefId("replacement_shirt");
                f.mStore.insertStatic(shirt);
                ManualRef replacement(f.mStore, shirt.mId);
                auto item = store.addNewStack(replacement.getPtr(), actor == 0 ? 2 : -2);
                f.mWorld.registerPtr(*item);
                f.mItems[actor] = *item;
                f.mEvents.clear();
                const auto before = f.snapshot();
                auto prepared = f.prepare(actor, true);
                require(prepared.result().mSlots[InventoryStore::Slot_Shirt] == item->getCellRef().getRefNum()
                        && prepared.result().mItems.size() == 4 && prepared.result().mEffects.size() == 6
                        && prepared.result().mItems[0].mCount == 0
                        && prepared.result().mItems[1].mCount == (actor == 0 ? 3 : -5),
                    "equipment replacement did not restack old shirt then split/equip new shirt");
                f.unchanged(before);
            }
            PlainEquipmentResult retained;
            {
                PlainEquipmentFixture f;
                retained = f.prepare(0, true).result();
            }
            require(retained.mItems.size() == 2 && retained.mEffects.size() == 4 && retained.mSlots[InventoryStore::Slot_Shirt].isSet(),
                "owned equipment result did not survive fixture/preparation destruction");
        }
    };


    void checkPlainEquipment(std::string_view filter, const std::filesystem::path& scratch)
    {
        if (filter == "inventory-equipment-quest-guards")
        {
            PlainEquipmentFixture::checkQuestTransferGuards();
            return;
        }
        if (filter == "inventory-equipment-door-session")
        {
            PlainEquipmentFixture::checkDoorSession(scratch);
            return;
        }
        if (filter == "inventory-equipment-container-prepared")
        {
            PlainEquipmentFixture::checkPreparedContainer(scratch);
            return;
        }
        if (filter == "inventory-equipment-container")
        {
            PlainEquipmentFixture::checkConnected(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-container-recovery")
        {
            PlainEquipmentFixture::checkConnectedRecovery(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-container-state")
        {
            PlainEquipmentFixture::checkConnectedState(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-container-allocations")
        {
            PlainEquipmentFixture::checkConnectedAllocations(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-connected-allocations")
        {
            PlainEquipmentFixture::checkConnectedAllocations(scratch);
            return;
        }
        if (filter == "inventory-equipment-connected-state")
        {
            PlainEquipmentFixture::checkConnectedState(scratch);
            return;
        }
        if (filter == "inventory-equipment-connected-recovery")
        {
            PlainEquipmentFixture::checkConnectedRecovery(scratch);
            return;
        }
        if (filter == "inventory-equipment-connected")
        {
            PlainEquipmentFixture::checkConnected(scratch);
            return;
        }
        if (filter == "inventory-equipment-transfer-preparation")
        {
            PlainEquipmentFixture::checkTransferPreparation(scratch);
            return;
        }
        if (filter == "inventory-equipment-runtime")
        {
            PlainEquipmentFixture::checkRuntime(scratch);
            return;
        }
        if (filter == "inventory-equipment-scripted-guards")
        {
            PlainEquipmentFixture::checkScriptedGuards(scratch);
            return;
        }
        if (filter == "inventory-equipment-scripted-durability")
        {
            PlainEquipmentFixture::checkEnchantedDurability(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-scripted-allocations")
        {
            PlainEquipmentFixture::checkEnchantedAllocations(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-scripted")
        {
            PlainEquipmentFixture::checkEnchanted(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-script-locals")
        {
            PlainEquipmentFixture::checkItemLocals();
            return;
        }
        if (filter == "inventory-equipment-npc-initialization")
        {
            PlainEquipmentFixture::checkAutoNpcInitialization();
            return;
        }
        if (filter == "inventory-equipment-enchanted-allocations")
        {
            PlainEquipmentFixture::checkEnchantedAllocations(scratch);
            return;
        }
        if (filter == "inventory-equipment-enchanted-guards")
        {
            PlainEquipmentFixture::checkEnchantedGuards(scratch);
            return;
        }
        if (filter == "inventory-equipment-enchanted-durability")
        {
            PlainEquipmentFixture::checkEnchantedDurability(scratch);
            return;
        }
        if (filter == "inventory-equipment-enchanted")
        {
            PlainEquipmentFixture::checkEnchanted(scratch);
            return;
        }
        if (filter == "inventory-equipment-command")
        {
            PlainEquipmentFixture::checkCommand(scratch);
            return;
        }
        if (filter == "inventory-equipment-command-guards")
        {
            PlainEquipmentFixture::checkCommandGuards(scratch);
            return;
        }
        if (filter == "inventory-equipment-command-boundaries")
        {
            PlainEquipmentFixture::checkRestartContinuationBoundaries(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-command-restart")
        {
            PlainEquipmentFixture::checkRestartContinuation(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-command-allocations")
        {
            PlainEquipmentFixture::checkRestartContinuationAllocations(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-command-persistence")
        {
            PlainEquipmentFixture::checkRestartContinuationPersistence(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-command-recovery")
        {
            PlainEquipmentFixture::checkRestartContinuationRecovery(scratch, false, true);
            return;
        }
        if (filter == "inventory-equipment-command-recovery-allocations")
        {
            PlainEquipmentFixture::checkRestartContinuationRecovery(scratch, true, true);
            return;
        }
        if (filter == "inventory-equipment-restart-continuation-boundaries")
        {
            PlainEquipmentFixture::checkRestartContinuationBoundaries(scratch);
            return;
        }
        if (filter == "inventory-equipment-restart-continuation-allocations")
        {
            PlainEquipmentFixture::checkRestartContinuationAllocations(scratch);
            return;
        }
        if (filter == "inventory-equipment-restart-continuation-recovery-allocations")
        {
            PlainEquipmentFixture::checkRestartContinuationRecovery(scratch, true);
            return;
        }
        if (filter == "inventory-equipment-restart-continuation-recovery")
        {
            PlainEquipmentFixture::checkRestartContinuationRecovery(scratch);
            return;
        }
        if (filter == "inventory-equipment-restart-continuation-guards")
        {
            PlainEquipmentFixture::checkRestartContinuationGuards(scratch);
            return;
        }
        if (filter == "inventory-equipment-restart-continuation-persistence")
        {
            PlainEquipmentFixture::checkRestartContinuationPersistence(scratch);
            return;
        }
        if (filter == "inventory-equipment-restart-continuation")
        {
            PlainEquipmentFixture::checkRestartContinuation(scratch);
            return;
        }
        if (filter == "inventory-equipment-restart-staging")
        {
            PlainEquipmentFixture::checkRestartStaging();
            return;
        }
        if (filter == "inventory-equipment-restart")
        {
            PlainEquipmentFixture::checkRestartSuccess(scratch);
            return;
        }
        if (filter == "inventory-equipment-restart-guards")
        {
            PlainEquipmentFixture::checkRestartGuards();
            return;
        }
        if (filter == "inventory-equipment-restart-read")
        {
            PlainEquipmentFixture::checkRestartReadFailures(scratch);
            return;
        }
        if (filter == "inventory-equipment-restart-allocations")
        {
            PlainEquipmentFixture::checkRestartAllocations(scratch);
            return;
        }
        if (filter == "inventory-equipment-commit-guards")
        {
            PlainEquipmentFixture::checkCommitGuards(scratch);
            return;
        }
        if (filter == "inventory-equipment-commit-persistence")
        {
            PlainEquipmentFixture::checkCommitPersistence(scratch);
            return;
        }
        if (filter == "inventory-equipment-commit-allocations")
        {
            PlainEquipmentFixture::checkCommitAllocations(scratch);
            return;
        }
        if (filter == "inventory-equipment-commit")
        {
            PlainEquipmentFixture::checkDurableSuccess(scratch);
            return;
        }
        if (filter == "inventory-equipment-installation")
        {
            PlainEquipmentFixture::checkInstallationPreparation();
            return;
        }
        if (filter == "inventory-equipment-file-bounds")
        {
            PlainEquipmentFixture::checkFileBounds(scratch);
            return;
        }
        if (filter == "inventory-equipment-file-allocations")
        {
            PlainEquipmentFixture::checkFileAllocations(scratch);
            return;
        }
        if (filter == "inventory-equipment-file-guards")
        {
            PlainEquipmentFixture::checkFileGuards(scratch);
            return;
        }
        if (filter == "inventory-equipment-file-restart")
        {
            PlainEquipmentFixture::checkRestore(true, scratch);
            return;
        }
        if (filter == "inventory-equipment-file-write")
        {
            PlainEquipmentFixture::checkFileWrite(scratch);
            return;
        }
        if (filter == "inventory-equipment-codec-bounds")
        {
            PlainEquipmentFixture::checkCodecBounds();
            return;
        }
        if (filter == "inventory-equipment-codec-allocations")
        {
            PlainEquipmentFixture::checkCodecAllocations();
            return;
        }
        if (filter == "inventory-equipment-codec-guards")
        {
            PlainEquipmentFixture::checkCodecGuards();
            return;
        }
        if (filter == "inventory-equipment-codec")
        {
            PlainEquipmentFixture::checkRestore(true);
            return;
        }
        if (filter == "inventory-equipment-codec-encode")
        {
            PlainEquipmentFixture::checkCodecEncode();
            return;
        }
        if (filter == "inventory-equipment-export")
        {
            PlainEquipmentFixture::checkExport();
            return;
        }
        if (filter == "inventory-equipment-restore")
        {
            PlainEquipmentFixture::checkRestore();
            return;
        }
        if (filter == "inventory-equipment-value-guards")
        {
            PlainEquipmentFixture::checkValueGuards();
            return;
        }
        if (filter == "inventory-equipment-value-allocations")
        {
            PlainEquipmentFixture::checkValueAllocations();
            return;
        }
        if (filter == "inventory-equipment-guards")
        {
            PlainEquipmentFixture::checkGuards();
            return;
        }
        if (filter == "inventory-equipment-allocations")
        {
            PlainEquipmentFixture::checkAllocations();
            return;
        }
        PlainEquipmentFixture fixture;
        if (filter == "inventory-equipment-seam")
            fixture.checkSeam();
        else if (filter == "inventory-equipment-preparation")
            fixture.checkPreparation();
        else
            throw std::runtime_error("unknown equipment filter");
        std::cout << "two-actor stock clothing split/restack and explicit effects verified\n";
    }
}
