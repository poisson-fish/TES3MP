#include "desktop_automation.hpp"
#include "engine_coordinator.hpp"

#include "../mwbase/environment.hpp"
#include "../mwbase/inputmanager.hpp"
#include "../mwinput/actions.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwworld/scene.hpp"
#include "../mwgui/container.hpp"
#include "../mwgui/countdialog.hpp"
#include "../mwgui/dialogue.hpp"
#include "../mwgui/inventorywindow.hpp"
#include "../mwgui/hud.hpp"
#include "../mwgui/itemview.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/placedrefid.hpp"
#include "../mwworld/inventoryrecordid.hpp"
#include "../mwworld/player.hpp"
#include "../mwworld/manualref.hpp"
#include "../mwworld/containerstore.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/combat.hpp"
#include "../mwmechanics/spellcasting.hpp"
#include "../mwrender/animation.hpp"
#include "../mwrender/camera.hpp"
#include "../mwrender/renderingmanager.hpp"
#include "../mwrender/postprocessor.hpp"
#include "../mwphysics/raycasting.hpp"
#include "../mwworld/esmstore.hpp"
#include <condition_variable>
#include <mutex>
#include <cmath>
#include <iomanip>
#include <bit>
#include <map>
#include <components/debug/debuglog.hpp>
#include <components/esm3/loaddoor.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loadspel.hpp>
#include <osgDB/WriteFile>
#include <MyGUI_Button.h>
#include <MyGUI_EditBox.h>
#include <MyGUI_Gui.h>
#include <MyGUI_InputManager.h>
#include <MyGUI_ProgressBar.h>
#include <SDL_events.h>

#include <stdexcept>

namespace TES3MP::OpenMWAdapter
{
    namespace
    {
        // The capture resolves the server's placed container or corpse,
        // real GUI models and their click/count/drop delegates. No inventory command
        // or local gameplay mutation is synthesized by the evidence driver.
        MWWorld::Ptr placedContainer(ContainerId id)
        {
            MWWorld::Ptr result;
            const auto expected = MWWorld::localPlacedRef(id.value(),
                MWBase::Environment::get().getWorld()->getContentFiles());
            if (!expected) return result;
            auto* cell = MWBase::Environment::get().getWorldScene()->getCurrentCell();
            if (cell)
            {
                cell->forEachType<ESM::Container>([&](const MWWorld::Ptr& ptr) {
                    const auto ref = ptr.getCellRef().getRefNum();
                    if (ref == *expected)
                        result = ptr;
                    return result.isEmpty();
                });
                cell->forEachType<ESM::NPC>([&](const MWWorld::Ptr& ptr) {
                    if (ptr.getCellRef().getRefNum() == *expected) result = ptr;
                    return result.isEmpty();
                });
                cell->forEachType<ESM::Creature>([&](const MWWorld::Ptr& ptr) {
                    if (ptr.getCellRef().getRefNum() == *expected) result = ptr;
                    return result.isEmpty();
                });
            }
            return result;
        }

        MWGui::ContainerWindow* containerWindow()
        {
            for (auto* window : MWBase::Environment::get().getWindowManager()->getGuiModeWindows(MWGui::GM_Container))
                if (auto* container = dynamic_cast<MWGui::ContainerWindow*>(window))
                    return container;
            throw std::runtime_error("Native evidence container window missing");
        }

        using ItemKey = std::tuple<uint64_t, uint32_t, uint32_t, uint64_t>;
        ItemKey key(const CanonicalItemStack& item)
        {
            return {item.prototypeId.value(), item.condition, item.enchantmentCharge,
                item.soulPrototype ? item.soulPrototype->value() : 0};
        }
        ItemKey key(const MWWorld::Ptr& item)
        {
            const auto& ref = item.getCellRef();
            return {MWWorld::inventoryRecordId(ref.getRefId()), std::bit_cast<uint32_t>(ref.getCharge()),
                std::bit_cast<uint32_t>(ref.getEnchantmentCharge()),
                ref.getSoul().empty() ? 0 : MWWorld::inventoryRecordId(ref.getSoul())};
        }
        struct GuiScreenshotCallback : public osg::Drawable::DrawCallback
        {
            explicit GuiScreenshotCallback(osg::Image* image)
                : mImage(image)
            {
            }
            void drawImplementation(osg::RenderInfo& renderInfo, const osg::Drawable*) const override
            {
                const osg::Viewport* vp = renderInfo.getState() ? renderInfo.getState()->getCurrentViewport() : nullptr;
                const int screenW = vp ? static_cast<int>(vp->width()) : 0;
                const int screenH = vp ? static_cast<int>(vp->height()) : 0;
                if (screenW > 0 && screenH > 0)
                    mImage->readPixels(0, 0, screenW, screenH, GL_RGB, GL_UNSIGNED_BYTE);
                std::lock_guard<std::mutex> lock(mMutex);
                mDone = true;
                mCondition.notify_all();
            }
            void wait() const
            {
                std::unique_lock<std::mutex> lock(mMutex);
                mCondition.wait_for(lock, std::chrono::seconds(2), [this] { return mDone; });
            }
            osg::ref_ptr<osg::Image> mImage;
            mutable std::mutex mMutex;
            mutable std::condition_variable mCondition;
            mutable bool mDone = false;
        };

        osg::Camera* findGuiCamera(osg::Group* group)
        {
            if (!group)
                return nullptr;
            for (unsigned int i = 0; i < group->getNumChildren(); ++i)
            {
                osg::Node* child = group->getChild(i);
                if (!child)
                    continue;
                if (child->getName() == "GUI Root")
                {
                    if (auto* guiGroup = child->asGroup())
                        for (unsigned int j = 0; j < guiGroup->getNumChildren(); ++j)
                            if (auto* cam = dynamic_cast<osg::Camera*>(guiGroup->getChild(j)))
                                return cam;
                }
                if (auto* subgroup = child->asGroup())
                    if (auto* cam = findGuiCamera(subgroup))
                        return cam;
            }
            return nullptr;
        }
        uint64_t characterId(std::string_view record)
        {
            const auto id = characterRecordId(record);
            if (!id) throw std::runtime_error("Traversal character record invalid");
            return *id;
        }
        bool matches(MWGui::ItemView& view, const std::vector<CanonicalItemStack>& expected)
        {
            view.update();
            std::map<ItemKey, uint64_t> observed, wanted;
            auto* model = view.getModel();
            for (size_t i = 0; i < model->getItemCount(); ++i)
            {
                const auto& item = model->getItem(int(i));
                observed[key(item.mBase)] += item.mCount;
            }
            for (const auto& item : expected) wanted[key(item)] += item.count;
            if (observed != wanted)
            {
                Log(Debug::Error) << "Native GUI mismatch: observed groups=" << observed.size() << " expected=" << wanted.size();
                for (const auto& [item, count] : observed)
                    Log(Debug::Error) << "GUI item=" << std::get<0>(item) << " count=" << count
                        << " condition=" << std::get<1>(item) << " charge=" << std::get<2>(item);
                for (const auto& [item, count] : wanted)
                    Log(Debug::Error) << "Expected item=" << std::get<0>(item) << " count=" << count
                        << " condition=" << std::get<1>(item) << " charge=" << std::get<2>(item);
            }
            return observed == wanted;
        }

        void clickItem(MWGui::ItemView& view, const CanonicalItemStack& stack)
        {
            view.update();
            auto* model = view.getModel();
            for (std::size_t i = 0; i < model->getItemCount(); ++i)
            {
                const auto item = model->getItem(static_cast<int>(i));
                if (key(item.mBase) != key(stack))
                    continue;
                view.eventItemClicked(static_cast<int>(i));
                if (item.mCount > 1)
                {
                    auto* dialog = MWBase::Environment::get().getWindowManager()->getCountDialog();
                    if (!dialog->isVisible())
                        throw std::runtime_error("Native evidence count dialog missing");
                    dialog->setCount(int(stack.count));
                    auto* ok = dialog->getWidget("OkButton");
                    ok->eventMouseButtonClick(ok);
                }
                return;
            }
            throw std::runtime_error("Native evidence item missing from GUI");
        }
    }

    bool DesktopAutomation::nativeInventoryRole() const noexcept
    {
        return mRole == DesktopAutomationRole::NativePut || mRole == DesktopAutomationRole::NativeTake
            || mRole == DesktopAutomationRole::NativeTraversal
            || mRole == DesktopAutomationRole::NativeRecoverOne || mRole == DesktopAutomationRole::NativeRecoverTwo;
    }

    ProviderResult DesktopAutomation::advanceCharacterCreation(MonotonicInstant now) noexcept
    {
        if (mRole != DesktopAutomationRole::NativeTraversal || mFinished) return ProviderResult::Accepted;
        try { advanceNativeTraversal(now); }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "Native character evidence failed: " << error.what();
            finish(false);
        }
        return ProviderResult::Accepted;
    }

    std::optional<InventoryTransactionCapture> DesktopAutomation::captureInventoryTransaction() noexcept
    {
        auto captured = nativeInventoryRole() && mDesktopInput ? mDesktopInput->captureInventoryTransaction() : std::nullopt;
        if (captured)
            writeNativeInventory(captured->kind == InventoryTransactionKind::PutIntoContainer
                ? "native_put_intent_captured" : "native_take_intent_captured");
        return captured;
    }

    void DesktopAutomation::clearSessionState() noexcept
    {
        if (nativeInventoryRole() && mDesktopInput)
            mDesktopInput->clearSessionState();
    }

    void DesktopAutomation::writeNativeInventory(std::string_view event)
    {
        if (mRole == DesktopAutomationRole::NativeTraversal && mEvidenceEvents >= MaximumEvidenceEvents) return;
        if (!mOutput || mEvidenceEvents >= MaximumEvidenceEvents)
            throw std::runtime_error("Native evidence event budget exhausted");
        mOutput << "{\"event\":\"" << event << "\",\"role\":\"" << roleName()
                << "\",\"player_count\":" << mNativePlayerCount.value_or(0)
                << ",\"container_count\":" << mNativeContainerCount.value_or(0)
                << ",\"container_id\":" << (mNativeContainerId ? mNativeContainerId->value() : 0)
                << ",\"container_lock\":" << mNativeContainerLock
                << ",\"container_contact_revision\":" << mNativeContainerContact
                << ",\"rendered_container_locked\":" << (mNativeContainerId
                    && !placedContainer(*mNativeContainerId).isEmpty()
                    && placedContainer(*mNativeContainerId).getCellRef().isLocked() ? "true" : "false")
                << ",\"container_window_open\":" << (MWBase::Environment::get().getWindowManager()
                    ->containsMode(MWGui::GM_Container) ? "true" : "false")
                << ",\"inventory_revision\":" << mNativeRevision << ",\"resumes\":" << mResumes;
        const auto write = [&](const char* name, const auto& stacks) {
            mOutput << ",\"" << name << "\":[";
            bool comma = false;
            for (const auto& item : stacks)
            {
                if (comma) mOutput << ',';
                comma = true;
                mOutput << "{\"stack\":" << item.stackId.value() << ",\"item\":" << item.prototypeId.value()
                    << ",\"count\":" << item.count << ",\"condition\":" << item.condition
                    << ",\"charge\":" << item.enchantmentCharge << ",\"soul\":"
                    << (item.soulPrototype ? item.soulPrototype->value() : 0) << '}';
            }
            mOutput << ']';
        };
        write("player", mNativePlayerStacks); write("container", mNativeContainerStacks);
        mOutput << "}\n";
        mOutput.flush();
        ++mEvidenceEvents;
    }

    ProviderResult DesktopAutomation::applyNativeDoors(
        const ReliableGroundItemBaseline& groundItems, MonotonicInstant receivedAt) noexcept
    try
    {
        const auto result = mPresentation.applyNativeDoors(groundItems, receivedAt);
        if (result != ProviderResult::Accepted || mRole != DesktopAutomationRole::NativeTraversal) return result;
        auto doors = groundItems.doors;
        if (groundItems.door) doors.push_back(*groundItems.door);
        for (const auto& neighbor : groundItems.neighbors)
            doors.insert(doors.end(), neighbor.doors.begin(), neighbor.doors.end());
        if (doors == mPresentedNativeDoors) return result;
        if (mEvidenceEvents >= MaximumEvidenceEvents)
        {
            // Recording is bounded; its limit cannot revoke a successful door install.
            if (!mDoorEvidenceLimitReported)
            {
                Log(Debug::Info) << "TES3MP door update applied after capture limit: placement="
                    << (doors.empty() ? 0 : doors.front().placement) << " motion="
                    << (doors.empty() ? 0 : doors.front().motion);
                mDoorEvidenceLimitReported = true;
            }
            mPresentedNativeDoors = std::move(doors);
            return result;
        }
        auto world = MWBase::Environment::get().getWorld();
        std::map<uint64_t, float> rendered;
        std::map<uint64_t, bool> renderedLocks;
        for (auto* cell : MWBase::Environment::get().getWorldScene()->getActiveCells())
            cell->forEachType<ESM::Door>([&](const MWWorld::Ptr& ptr) {
                const auto id = MWWorld::placedRefId(ptr.getCellRef().getRefNum(), world->getContentFiles());
                if (id && std::ranges::find(doors, *id, &NativeDoorSnapshot::placement) != doors.end())
                {
                    rendered.emplace(*id, ptr.getRefData().getPosition().rot[2]);
                    renderedLocks.emplace(*id, ptr.getCellRef().isLocked());
                }
                return true;
            });
        for (const auto& door : doors)
        {
            const auto visual = rendered.find(door.placement);
            const auto locked = renderedLocks.find(door.placement);
            if (visual == rendered.end() || visual->second != door.angle || locked == renderedLocks.end()
                || locked->second != (door.lockLevel > 0)) return ProviderResult::PresentationFailed;
        }
        mOutput << "{\"event\":\"native_door_presented\",\"time_ns\":" << receivedAt.nanoseconds()
                << ",\"revision\":" << groundItems.header.canonicalRevision.value() << ",\"doors\":[";
        bool comma = false;
        for (const auto& door : doors)
        {
            const auto visual = rendered.find(door.placement);
            if (comma) mOutput << ',';
            comma = true;
            mOutput << "{\"id\":" << door.placement << ",\"motion\":" << door.motion
                    << ",\"angle\":" << door.angle << ",\"rendered_angle\":" << visual->second
                    << ",\"lock\":" << door.lockLevel
                    << ",\"rendered_locked\":" << (renderedLocks.at(door.placement) ? "true" : "false")
                    << ",\"contact_revision\":" << door.contactRevision
                    << ",\"direction\":" << unsigned(door.direction)
                    << ",\"blocked\":" << (door.blocked ? "true" : "false") << '}';
        }
        mOutput << "]}\n";
        mOutput.flush();
        ++mEvidenceEvents;
        mPresentedNativeDoors = std::move(doors);
        return result;
    }
    catch (...) { return ProviderResult::PresentationFailed; }

    void DesktopAutomation::writeNativeTraversal(std::string_view event)
    {
        if (!mOutput || !mTraversalGround)
            throw std::runtime_error("Traversal evidence unavailable");
        if (mEvidenceEvents >= MaximumEvidenceEvents) return;
        auto world = MWBase::Environment::get().getWorld();
        const auto player = world->getPlayerPtr();
        auto* cell = player.getCell();
        const auto focus = world->getFocusObject();
        std::map<uint64_t, uint64_t> visible, expected;
        const auto add = [](auto& counts, const MWWorld::Ptr& ptr) {
            // Stock gold copies become coin counts in the rendered world.
            const bool gold = ptr.getClass().isGold(ptr);
            const auto id = gold ? ESM::RefId::stringRefId("gold_001") : ptr.getCellRef().getRefId();
            counts[MWWorld::inventoryRecordId(id)] += uint64_t(ptr.getCellRef().getCount())
                * (gold ? ptr.getClass().getValue(ptr) : 1);
        };
        size_t originals = 0;
        cell->forEach([&](const MWWorld::Ptr& ptr) {
            if (!ptr.getRefData().getBaseNode() || !ptr.getRefData().isEnabled()
                || ptr.getCellRef().getCount() <= 0 || !ptr.getClass().isItem(ptr)
                // Loadout::placedItems excludes these authored tutorial props;
                // they have no canonical ground-item publication to compare.
                || (ptr.getCellRef().getRefNum().hasContentFile() && MWWorld::passiveScriptedItem(ptr)))
                return true;
            add(visible, ptr);
            const auto placed = MWWorld::placedRefId(ptr.getCellRef().getRefNum(), world->getContentFiles());
            if (placed && std::ranges::binary_search(mTraversalGround->nativePlacements, *placed)) ++originals;
            return true;
        });
        if (!mTraversalGround->items.empty())
        {
            const auto records = MWWorld::inventoryRecords(*MWBase::Environment::get().getESMStore());
            for (const auto& item : mTraversalGround->items)
            {
                MWWorld::ManualRef ref(*MWBase::Environment::get().getESMStore(),
                    records.at(item.stack.prototypeId.value()), static_cast<int>(item.stack.count));
                add(expected, ref.getPtr());
            }
        }
        const auto& pos = player.getRefData().getPosition();
        const auto& stats = player.getClass().getCreatureStats(player);
        std::map<ItemKey, uint64_t> installedInventory, expectedInventory;
        for (const auto& item : player.getClass().getContainerStore(player))
            installedInventory[key(item)] += item.getCellRef().getCount();
        for (const auto& item : mNativePlayerStacks) expectedInventory[key(item)] += item.count;
        const auto* body = player.get<ESM::NPC>()->mBase;
        const auto cellSpace = [](const CellId& id) {
            return id.asInterior() ? id.asInterior()->cellSpace().value() : id.asExterior()->worldspace().value();
        };
        mOutput << "{\"event\":\"traversal_" << event << "\",\"sequence\":" << mTraversalSequence
                << ",\"cell\":" << std::quoted(cell->getCell()->getId().toString())
                << ",\"authority_cell\":" << (mSelfCell ? cellSpace(*mSelfCell) : 0)
                << ",\"baseline_cell\":" << cellSpace(mTraversalGround->cell)
                << ",\"resumes\":" << mResumes
                << ",\"inventory_matches\":" << (installedInventory == expectedInventory ? "true" : "false")
                << ",\"local_race\":" << std::quoted(body->mRace.toString())
                << ",\"local_head\":" << std::quoted(body->mHead.toString())
                << ",\"local_hair\":" << std::quoted(body->mHair.toString())
                << ",\"local_male\":" << (body->isMale() ? "true" : "false")
                << ",\"local_ai_active\":" << (MWBase::Environment::get().getMechanicsManager()->isAIActive() ? "true" : "false")
                << ",\"player_health\":" << stats.getHealth().getCurrent()
                << ",\"player_dead\":" << (stats.isDead() ? "true" : "false")
                << ",\"position\":[" << pos.pos[0] << ',' << pos.pos[1] << ',' << pos.pos[2]
                << "],\"focus\":" << std::quoted(focus.isEmpty() ? std::string{} : focus.getCellRef().getRefId().toString())
                << ",\"ground_matches\":" << (visible == expected ? "true" : "false")
                << ",\"visible_originals\":" << originals << ",\"ground\":[";
        bool comma = false;
        for (const auto& item : mTraversalGround->items)
        {
            if (comma) mOutput << ',';
            comma = true;
            mOutput << "{\"stack\":" << item.stack.stackId.value() << ",\"item\":"
                    << item.stack.prototypeId.value() << ",\"count\":" << item.stack.count
                    << ",\"position\":[" << item.position.x() / 1024.f << ',' << item.position.y() / 1024.f
                    << ',' << item.position.z() / 1024.f << "]}";
        }
        mOutput << "],\"visible_ground\":[";
        comma = false;
        for (const auto& [id, count] : visible)
        {
            if (comma) mOutput << ',';
            comma = true;
            mOutput << "{\"item\":" << id << ",\"count\":" << count << '}';
        }
        mOutput << "],\"expected_ground\":[";
        comma = false;
        for (const auto& [id, count] : expected)
        {
            if (comma) mOutput << ',';
            comma = true;
            mOutput << "{\"item\":" << id << ",\"count\":" << count << '}';
        }
        mOutput << "],\"teleports\":" << mTraversalGround->teleportDoors.size()
                << ",\"player_count\":" << mNativePlayerCount.value_or(0)
                << ",\"ground_count\":" << mTraversalGround->items.size()
                << ",\"peer_equipment\":[";
        bool peerComma = false;
        for (const auto& [peer, equipment] : mPresentation.renderedPlayerEquipment())
        {
            if (peerComma) mOutput << ',';
            peerComma = true;
            mOutput << "{\"player\":" << peer.value() << ",\"items\":[";
            for (size_t i = 0; i < equipment.size(); ++i)
            {
                if (i) mOutput << ',';
                mOutput << equipment[i];
            }
            mOutput << "]}";
        }
        mOutput << ']';
        mOutput << ",\"active_cells\":[";
        comma = false;
        for (const auto* active : MWBase::Environment::get().getWorldScene()->getActiveCells())
        {
            if (comma) mOutput << ',';
            comma = true;
            mOutput << std::quoted(active->getCell()->getId().toString());
        }
        mOutput << ']';
        if (event == "observe")
        {
            mOutput << ",\"rendered_npcs\":[";
            comma = false;
            const auto recordNpc = [&](const MWWorld::Ptr& ptr) {
                if (ptr.hasLiveReference() && ptr.getType() == ESM::NPC::sRecordId && ptr.getCell() == cell
                    && ptr.getRefData().isEnabled() && ptr.getRefData().getBaseNode())
                {
                    if (comma) mOutput << ',';
                    comma = true;
                    mOutput << std::quoted(ptr.getCellRef().getRefId().toString());
                }
            };
            cell->forEachType<ESM::NPC>([&](const MWWorld::Ptr& ptr) {
                recordNpc(ptr);
                return true;
            });
            std::vector<MWWorld::Ptr> replicas;
            mPresentation.appendMeleeTargets(replicas);
            for (const auto& ptr : replicas) recordNpc(ptr);
            mOutput << ']';
        }
        if (mTraversalGround->door)
        {
            mOutput << ",\"door_angle\":" << mTraversalGround->door->angle
                    << ",\"door_lock\":" << mTraversalGround->door->lockLevel
                    << ",\"door_contact_revision\":" << mTraversalGround->door->contactRevision
                    << ",\"door_direction\":" << unsigned(mTraversalGround->door->direction)
                    << ",\"door_blocked\":" << (mTraversalGround->door->blocked ? "true" : "false");
            const auto ref = MWWorld::localPlacedRef(mTraversalGround->door->placement, world->getContentFiles());
            cell->forEachType<ESM::Door>([&](const MWWorld::Ptr& ptr) {
                if (ref && ptr.getCellRef().getRefNum() == *ref)
                    mOutput << ",\"rendered_door_angle\":" << ptr.getRefData().getPosition().rot[2];
                return true;
            });
        }
        mOutput << "}\n";
        mOutput.flush();
        ++mEvidenceEvents;
        writeNativeInventory("traversal_inventory");
        if (event == "observe" && (visible != expected || originals != 0))
            throw std::runtime_error("Traversal rendered ground differs from committed baseline");
        if (event == "observe" && installedInventory != expectedInventory)
            throw std::runtime_error("Traversal installed inventory differs from committed baseline");
    }

    void DesktopAutomation::advanceNativeTraversal(MonotonicInstant now)
    {
        // Test-build-only, bounded local control. Gameplay actions use the same
        // Player activation and GUI delegates as a desktop user. Pose is explicit
        // same-cell test setup; it never changes cell or mutates server state.
        if (!mDesktopInput || !mCoordinator) return;
        if (const auto* confirmation = mCoordinator->confirmedCharacterProfile())
        {
            const auto observed = std::pair{confirmation->profile.revision().value(), confirmation->result};
            if (mObservedCharacterConfirmation != observed)
            {
                mOutput << "{\"event\":\"character_profile_confirmed\",\"revision\":" << observed.first
                    << ",\"result\":" << unsigned(observed.second)
                    << ",\"lifecycle\":" << unsigned(confirmation->profile.lifecycle())
                    << ",\"phase\":" << unsigned(confirmation->profile.phase())
                    << ",\"canonical_revision\":" << (confirmation->canonicalRevision ? confirmation->canonicalRevision->value() : 0)
                    << "}\n";
                mOutput.flush();
                ++mEvidenceEvents;
                mObservedCharacterConfirmation = observed;
            }
        }
        std::error_code error;
        const auto size = std::filesystem::file_size(mTraversalControl, error);
        if (error) return;
        if (size > 256) throw std::runtime_error("Traversal control exceeds 256 bytes");
        std::ifstream file(mTraversalControl);
        std::uint64_t sequence;
        std::string action;
        if (!(file >> sequence >> action) || sequence <= mTraversalSequence) return;
        if (sequence != mTraversalSequence + 1 || action.size() > 16)
            throw std::runtime_error("Traversal control sequence/action invalid");
        float x = 0, y = 0, z = 0, pitch = 0, yaw = 0;
        unsigned direction = ESM::Weapon::AT_Chop;
        float strength = 1.f;
        float endX = 0, endY = 0, endZ = 0;
        unsigned targetKind = 2;
        uint64_t targetId = 0;
        std::string record, trailing;
        std::optional<CharacterCreationChoice> characterChoice;
        if (action == "name" || action == "class" || action == "sign")
        {
            if (!(file >> std::quoted(record)) || record.empty() || record.size() > 64)
                throw std::runtime_error("Traversal character choice invalid");
            if (action == "name") characterChoice = SetCharacterName{record};
            else if (action == "class") characterChoice = SetCharacterClass{ClassRecordId::fromValue(characterId(record)).value()};
            else characterChoice = SetCharacterBirthsign{BirthsignRecordId::fromValue(characterId(record)).value()};
        }
        else if (action == "race")
        {
            std::string head, hair;
            unsigned male;
            if (!(file >> std::quoted(record) >> male >> std::quoted(head) >> std::quoted(hair))
                || record.empty() || head.empty() || hair.empty() || record.size() > 64 || head.size() > 64
                || hair.size() > 64 || male > 1)
                throw std::runtime_error("Traversal character appearance invalid");
            characterChoice = SetCharacterAppearance{{RaceRecordId::fromValue(characterId(record)).value(),
                HeadRecordId::fromValue(characterId(head)).value(), HairRecordId::fromValue(characterId(hair)).value(),
                male ? CharacterSex::Male : CharacterSex::Female}};
        }
        else if (action == "complete") characterChoice = CompleteCharacterCreation{};
        if (action == "uiclick")
        {
            if (!(file >> x >> y) || !std::isfinite(x) || !std::isfinite(y)
                || x < 0 || y < 0 || x > 8192 || y > 8192)
                throw std::runtime_error("Traversal UI coordinates invalid");
        }
        else if (action == "uimode")
        {
            if (!(file >> record) || (record != "class" && record != "review"))
                throw std::runtime_error("Traversal UI mode invalid");
        }
        else if (action == "uitext")
        {
            if (!(file >> std::quoted(record)) || record.empty() || record.size() > 64
                || !std::ranges::all_of(record, [](unsigned char c) { return c >= 32 && c < 127; }))
                throw std::runtime_error("Traversal UI text invalid");
        }
        if (action == "pose")
        {
            if (!(file >> x >> y >> z >> pitch >> yaw) || !std::isfinite(x) || !std::isfinite(y)
                || !std::isfinite(z) || !std::isfinite(pitch) || !std::isfinite(yaw)
                || std::abs(x) > 1048576 || std::abs(y) > 1048576 || std::abs(z) > 1048576
                || std::abs(pitch) > 1.5f || std::abs(yaw) > 6.3f)
                throw std::runtime_error("Traversal setup pose invalid");
        }
        else if (action == "facepoint")
        {
            if (!(file >> x >> y >> z) || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)
                || std::abs(x) > 1048576 || std::abs(y) > 1048576 || std::abs(z) > 1048576)
                throw std::runtime_error("Traversal camera target invalid");
        }
        else if (action == "swing" || action == "swingat")
        {
            if (!(file >> direction >> strength) || direction > 2 || !std::isfinite(strength)
                || strength < 0.f || strength > 1.f)
                throw std::runtime_error("Traversal swing arguments invalid");
            if (action == "swingat" && (!(file >> targetId) || !targetId))
                throw std::runtime_error("Traversal swing target invalid");
        }
        else if (action == "shoot")
        {
            if (!(file >> strength) || !std::isfinite(strength) || strength < 0.f || strength > 1.f)
                throw std::runtime_error("Traversal shoot strength invalid");
        }
        else if (action == "use")
        {
            if (!(file >> direction) || direction > 1)
                throw std::runtime_error("Traversal use button state invalid");
        }
        else if (action == "probe" || action == "actorprobe")
        {
            if (!(file >> x >> y >> z >> endX >> endY >> endZ))
                throw std::runtime_error("Traversal probe coordinates missing");
            for (const auto value : {x, y, z, endX, endY, endZ})
                if (!std::isfinite(value) || std::abs(value) > 1048576)
                    throw std::runtime_error("Traversal probe coordinates invalid");
        }
        else if (action == "activate" || action == "put" || action == "take" || action == "drop" || action == "equip" || action == "cast" || action == "castactor"
            || action == "castdoor" || action == "castcontainer" || action == "castat" || action == "castpredict"
            || action == "dialogue" || action == "dialoguestart" || action == "dialoguetopic" || action == "facenpc"
            || action == "activatenpc")
        {
            if (!(file >> std::quoted(record)) || record.size() > 64)
                throw std::runtime_error("Traversal record argument invalid");
            if ((action == "castat" || action == "castpredict") && (!(file >> targetKind >> targetId) || targetKind < 1 || targetKind > 2 || !targetId))
                throw std::runtime_error("Traversal spell target invalid");
        }
        else if (action == "selectcontainer")
        {
            if (!(file >> targetId) || !ContainerId::fromValue(targetId))
                throw std::runtime_error("Traversal container selection invalid");
        }
        else if (action == "dialoguechoice")
        {
            if (!(file >> targetId) || targetId > INT32_MAX)
                throw std::runtime_error("Traversal dialogue choice invalid");
        }
        if (file >> trailing) throw std::runtime_error("Trailing traversal control input");
        if (action == "stoptrace")
        {
            mTraversalSequence = sequence;
            writeNativeTraversal(action);
            mEvidenceEvents = MaximumEvidenceEvents;
            return;
        }
        if (action == "uistate" || action == "uiclick" || action == "uirefresh" || action == "uimode"
            || action == "uitext")
        {
            auto windows = MWBase::Environment::get().getWindowManager();
            if (action == "uimode") windows->pushGuiMode(record == "class" ? MWGui::GM_Class : MWGui::GM_Review);
            if (action == "uirefresh") windows->allow(MWGui::GW_Magic);
            if (action == "uiclick")
            {
                auto& input = MyGUI::InputManager::getInstance();
                input.injectMouseMove(int(x), int(y), 0);
                input.injectMousePress(int(x), int(y), MyGUI::MouseButton::Left);
                input.injectMouseRelease(int(x), int(y), MyGUI::MouseButton::Left);
            }
            if (action == "uitext")
            {
                auto& input = MyGUI::InputManager::getInstance();
                auto* focus = input.getKeyFocusWidget();
                if (!focus || !focus->castType<MyGUI::EditBox>(false) || !focus->getVisible())
                    throw std::runtime_error("Traversal UI text requires focused edit box");
                for (unsigned char c : record)
                {
                    input.injectKeyPress(MyGUI::KeyCode::None, c);
                    input.injectKeyRelease(MyGUI::KeyCode::None);
                }
            }
            mTraversalSequence = sequence;
            mOutput << "{\"event\":\"traversal_ui\",\"sequence\":" << sequence
                << ",\"mode\":" << unsigned(windows->getMode()) << ",\"buttons\":[";
            unsigned visited = 0, buttons = 0;
            const auto inspect = [&](const auto& self, MyGUI::Widget* widget, unsigned depth) -> void {
                if (++visited > 4096 || depth > 32) throw std::runtime_error("Traversal UI exceeds widget bounds");
                if (!widget->getVisible()) return;
                if (auto* button = widget->castType<MyGUI::Button>(false); button && button->getEnabled())
                {
                    if (++buttons > 128) throw std::runtime_error("Traversal UI exceeds button bounds");
                    auto caption = button->getCaption().asUTF8();
                    for (char& c : caption) if (static_cast<unsigned char>(c) < 32) c = ' ';
                    const auto coord = button->getAbsoluteCoord();
                    mOutput << (buttons > 1 ? "," : "") << "{\"caption\":" << std::quoted(caption)
                        << ",\"x\":" << coord.left + coord.width / 2 << ",\"y\":" << coord.top + coord.height / 2 << "}";
                }
                for (size_t i = 0; i < widget->getChildCount(); ++i) self(self, widget->getChildAt(i), depth + 1);
            };
            auto roots = MyGUI::Gui::getInstance().getEnumerator();
            while (roots.next()) inspect(inspect, roots.current(), 0);
            mOutput << "]}\n";
            mOutput.flush();
            ++mEvidenceEvents;
            return;
        }
        if (characterChoice)
        {
            const auto revision = mCoordinator->characterProfileRevision().value();
            if (!mCoordinator->submitCharacterCreation(std::move(*characterChoice)))
                throw std::runtime_error("Traversal character submission unavailable");
            mTraversalSequence = sequence;
            mOutput << "{\"event\":\"character_choice_submitted\",\"sequence\":" << sequence
                << ",\"revision\":" << revision << ",\"action\":" << std::quoted(action) << "}\n";
            mOutput.flush();
            ++mEvidenceEvents;
            return;
        }
        if (!mTraversalGround || !mNativePlayerCount || !mSnapshots) return;
        // Spatial installation can precede the destination's reliable ground
        // baseline. Retry this control sequence once both refer to one cell;
        // comparing the new rendered room with the old baseline is invalid.
        if (mSelfCell && mTraversalGround->cell != *mSelfCell) return;
        auto world = MWBase::Environment::get().getWorld();
        auto wm = MWBase::Environment::get().getWindowManager();
        if (action == "pose")
        {
            world->toggleVanityMode(false);
            world->moveObject(world->getPlayerPtr(), osg::Vec3f(x,y,z));
            world->rotateObject(world->getPlayerPtr(), osg::Vec3f(pitch,0,yaw));
        }
        else if (action == "facepoint")
        {
            world->toggleVanityMode(false);
            const auto player = world->getPlayerPtr();
            auto pose = player.getRefData().getPosition();
            const auto eye = world->getRenderingManager()->getCamera()->getPosition();
            pose.rot[0] = std::atan2(float(eye.z()) - z, std::hypot(x - float(eye.x()), y - float(eye.y())));
            pose.rot[2] = std::atan2(x - pose.pos[0], y - pose.pos[1]);
            world->rotateObject(player, pose.asRotationVec3());
        }
        else if (action == "use")
        {
            if (wm->isGuiMode()) throw std::runtime_error("Traversal use requires game focus");
            // Follow mouse bindings, Lua controls and the stock charge/release
            // controller instead of submitting a melee hit directly.
            SDL_Event event{};
            event.type = direction ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
            event.button.button = SDL_BUTTON_LEFT;
            event.button.state = direction ? SDL_PRESSED : SDL_RELEASED;
            if (SDL_PushEvent(&event) != 1)
                throw std::runtime_error("Traversal use event could not be queued");
        }
        else if (action == "combatstats")
        {
            const auto player = world->getPlayerPtr();
            const auto& stats = player.getClass().getCreatureStats(player);
            MyGUI::ProgressBar* bar = nullptr;
            wm->getHud()->getWidget(bar, "Stamina");
            const auto* animation = world->getAnimation(player);
            mOutput << "{\"event\":\"traversal_combat_stats\",\"sequence\":" << sequence
                << ",\"race\":" << std::quoted(player.get<ESM::NPC>()->mBase->mRace.toString())
                << ",\"health\":" << stats.getHealth().getCurrent()
                << ",\"fatigue\":" << stats.getFatigue().getCurrent()
                << ",\"maximum_fatigue\":" << stats.getFatigue().getModified()
                << ",\"hud_fatigue\":" << bar->getProgressPosition()
                << ",\"hud_maximum_fatigue\":" << bar->getProgressRange()
                << ",\"weapon_drawn\":" << (stats.getDrawState() == MWMechanics::DrawState::Weapon ? "true" : "false")
                << ",\"committed_body\":" << (animation ? animation->committedBodyState() : 0)
                << ",\"committed_melee\":" << (animation && animation->hasCommittedMelee() ? "true" : "false")
                << "}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        else if (action == "hitrecoil")
        {
            if (wm->isGuiMode()) throw std::runtime_error("Traversal recoil requires game focus");
            // Inject one committed presentation frame to exercise the local
            // controller's interruption cleanup without mutating canonical combat.
            auto* animation = world->getAnimation(world->getPlayerPtr());
            if (!animation || !animation->setCommittedBody(4, 0.f, 1))
                throw std::runtime_error("Traversal recoil presentation unavailable");
        }
        else if (action == "readyweapon")
        {
            if (wm->isGuiMode()) throw std::runtime_error("Traversal ready weapon requires game focus");
            MWBase::Environment::get().getInputManager()->executeAction(MWInput::A_ToggleWeapon);
        }
        else if (action == "autowalk")
        {
            if (wm->isGuiMode()) throw std::runtime_error("Traversal movement requires game focus: mode="
                + std::to_string(int(wm->getMode())) + " console=" + std::to_string(wm->isConsoleMode()));
            MWBase::Environment::get().getInputManager()->executeAction(MWInput::A_AutoMove);
        }
        else if (action == "jump")
        {
            if (wm->isGuiMode()) throw std::runtime_error("Traversal jump requires game focus");
            MWBase::Environment::get().getInputManager()->executeAction(MWInput::A_Jump);
        }
        else if (action == "turnright")
        {
            auto position = world->getPlayerPtr().getRefData().getPosition();
            position.rot[2] += float(osg::PI_2);
            world->rotateObject(world->getPlayerPtr(), position.asRotationVec3());
        }
        else if (action == "thirdperson")
        {
            world->toggleVanityMode(false);
            if (world->isFirstPerson()) world->togglePOV(true);
        }
        else if (action == "facepeer" || action == "faceaway")
        {
            auto* desktop = dynamic_cast<DesktopPresentation*>(&mPresentation);
            const auto peer = desktop && mTraversalPeer
                ? desktop->renderedPlayerPosition(*mTraversalPeer) : std::nullopt;
            if (!peer) throw std::runtime_error("Traversal peer is not rendered");
            const auto& position = world->getPlayerPtr().getRefData().getPosition();
            const auto dx = (*peer)[0] - position.pos[0];
            const auto dy = (*peer)[1] - position.pos[1];
            world->toggleVanityMode(false);
            world->rotateObject(world->getPlayerPtr(), osg::Vec3f(.1f, 0,
                std::atan2(dx, dy) + (action == "faceaway" ? float(osg::PI) : 0.f)));
        }
        else if (action == "probe" || action == "actorprobe")
        {
            const osg::Vec3f from(x, y, z), to(endX, endY, endZ);
            const int mask = MWPhysics::CollisionType_World | MWPhysics::CollisionType_Door
                | (action == "actorprobe" ? MWPhysics::CollisionType_Actor : 0);
            const auto ray = world->getRayCasting()->castRay(from, to, mask);
            const auto sphere = world->getRayCasting()->castSphere(from, to, 1.f, mask);
            MWPhysics::RayCastingResult rendered{};
            const bool renderHit = world->castRenderingRay(rendered, from, to, true, action != "actorprobe");
            std::vector<MWWorld::Ptr> actorTargets;
            if (action == "actorprobe") mPresentation.appendMeleeTargets(actorTargets);
            const size_t renderedActors = std::ranges::count_if(actorTargets, [](const auto& ptr) {
                return ptr.hasLiveReference() && ptr.getRefData().isEnabled() && ptr.getRefData().getBaseNode();
            });
            mOutput << "{\"event\":\"traversal_collision_probe\",\"sequence\":" << sequence
                << ",\"physics_hit\":" << (ray.mHit ? "true" : "false")
                << ",\"projectile_hit\":" << (sphere.mHit ? "true" : "false")
                << ",\"render_hit\":" << (renderHit ? "true" : "false")
                << ",\"record\":" << std::quoted(ray.mHitObject.isEmpty() ? std::string{}
                    : ray.mHitObject.getCellRef().getRefId().toString())
                << ",\"render_record\":" << std::quoted(rendered.mHitObject.isEmpty() ? std::string{}
                    : rendered.mHitObject.getCellRef().getRefId().toString())
                << ",\"rendered_actors\":" << renderedActors
                << ",\"position\":[" << (ray.mHit ? ray.mHitPos.x() : 0.f) << ','
                << (ray.mHit ? ray.mHitPos.y() : 0.f) << ',' << (ray.mHit ? ray.mHitPos.z() : 0.f) << "]}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        else if (action == "drop" || action == "equip")
        {
            if (wm->isGuiMode()) throw std::runtime_error("Traversal drop requires game focus");
            const auto id = MWWorld::inventoryRecordId(ESM::RefId::stringRefId(record));
            const auto found = std::ranges::find_if(mNativePlayerStacks,
                [&](const auto& stack) { return stack.prototypeId.value() == id; });
            if (found == mNativePlayerStacks.end()) throw std::runtime_error("Traversal drop item missing");
            auto stack = *found;
            stack.count = 1;
            wm->pushGuiMode(MWGui::GM_Inventory);
            MWGui::ItemView* view = nullptr;
            wm->getInventoryWindow()->getWidget(view, "ItemView");
            clickItem(*view, stack);
            if (action == "drop") wm->getHud()->dropDraggedItem(.5f, .5f);
            else
            {
                auto* avatar = wm->getInventoryWindow()->getWidget("AvatarImage");
                avatar->eventMouseButtonClick(avatar);
            }
            wm->removeGuiMode(MWGui::GM_Inventory);
        }
        else if (action == "activate")
        {
            if (wm->isGuiMode())
                throw std::runtime_error("Traversal activation requires game focus");
            const auto focus = world->getFocusObject();
            if (focus.isEmpty() || focus.getCellRef().getRefId() != ESM::RefId::stringRefId(record))
                throw std::runtime_error("Traversal activation focus differs from requested record");
            world->getPlayer().activate();
        }
        else if (action == "dialoguestart" || action == "dialogue" || action == "facenpc" || action == "activatenpc")
        {
            std::vector<MWWorld::Ptr> targets;
            mPresentation.appendMeleeTargets(targets);
            MWWorld::Ptr speaker;
            for (const auto& ptr : targets)
                if (ptr.getCellRef().getRefId() == ESM::RefId::stringRefId(record))
                {
                    if (!speaker.isEmpty()) throw std::runtime_error("Traversal dialogue speaker is ambiguous");
                    speaker = ptr;
                }
            if (speaker.isEmpty()) throw std::runtime_error("Traversal dialogue speaker missing");
            if (action == "facenpc" || action == "activatenpc")
            {
                world->toggleVanityMode(false);
                const auto& target = speaker.getRefData().getPosition();
                const auto player = world->getPlayerPtr();
                auto pose = player.getRefData().getPosition();
                const auto eye = world->getRenderingManager()->getCamera()->getPosition();
                pose.rot[0] = std::atan2(float(eye.z()) - target.pos[2] - 64.f,
                    std::hypot(target.pos[0] - float(eye.x()), target.pos[1] - float(eye.y())));
                pose.rot[2] = std::atan2(target.pos[0] - pose.pos[0], target.pos[1] - pose.pos[1]);
                world->rotateObject(player, pose.asRotationVec3());
                if (action == "activatenpc")
                {
                    if (wm->isGuiMode()) throw std::runtime_error("Traversal NPC activation requires game focus");
                    if (world->getFocusObject() != speaker) return;
                    world->getPlayer().activate();
                }
                mTraversalSequence = sequence;
                writeNativeTraversal(action);
                return;
            }
            if (action == "dialoguestart")
            {
                if (wm->isGuiMode()) throw std::runtime_error("Traversal dialogue start requires game focus");
                wm->pushGuiMode(MWGui::GM_Dialogue, speaker);
            }
            if (!wm->containsMode(MWGui::GM_Dialogue))
                throw std::runtime_error("Traversal dialogue window is not open");
            const auto charm = speaker.getClass().getCreatureStats(speaker).getMagicEffects()
                .getOrDefault(ESM::MagicEffect::Charm).getMagnitude();
            const int disposition = MWBase::Environment::get().getMechanicsManager()
                ->getDerivedDisposition(speaker);
            if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            {
                mOutput << "{\"event\":\"traversal_dialogue_effect\",\"sequence\":" << sequence
                    << ",\"charm\":" << charm << ",\"disposition\":" << disposition << "}\n";
                mOutput.flush();
                ++mEvidenceEvents;
            }
        }
        else if (action == "dialoguetopic" || action == "dialoguechoice")
        {
            if (!wm->containsMode(MWGui::GM_Dialogue))
                throw std::runtime_error("Traversal dialogue window is not open");
            MWGui::DialogueWindow* dialogue = nullptr;
            for (auto* window : wm->getGuiModeWindows(MWGui::GM_Dialogue))
                if (auto* found = dynamic_cast<MWGui::DialogueWindow*>(window)) dialogue = found;
            if (!dialogue) throw std::runtime_error("Traversal dialogue window missing");
            if (action == "dialoguetopic") dialogue->onTopicActivated(record);
            else dialogue->onChoiceActivated(static_cast<int>(targetId));
        }
        else if (action == "dialogueclose")
        {
            if (!wm->containsMode(MWGui::GM_Dialogue))
                throw std::runtime_error("Traversal dialogue window is not open");
            wm->removeGuiMode(MWGui::GM_Dialogue);
        }
        else if (action == "contact")
        {
            if (wm->isGuiMode()) throw std::runtime_error("Traversal contact requires game focus");
            const auto player = world->getPlayerPtr();
            auto& inventory = player.getClass().getInventoryStore(player);
            const auto held = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
            const MWWorld::Ptr weapon = held == inventory.end() ? MWWorld::Ptr() : *held;
            const auto hit = MWMechanics::getHitContact(player, MWMechanics::getMeleeWeaponReach(player, weapon));
            mOutput << "{\"event\":\"traversal_contact\",\"sequence\":" << sequence
                << ",\"target\":" << std::quoted(hit.first.isEmpty() ? std::string{}
                    : hit.first.getCellRef().getRefId().toString())
                << ",\"mapped\":" << (!hit.first.isEmpty()
                    && mPresentation.captureMeleeAttack(hit.first, 1.f, 0) ? "true" : "false") << "}\n";
            mOutput.flush();
            ++mEvidenceEvents;
        }
        else if (action == "attack" || action == "swing" || action == "swingat")
        {
            if (wm->isGuiMode()) throw std::runtime_error("Traversal attack requires game focus");
            std::vector<MWWorld::Ptr> targets;
            if (action == "swingat") targets.push_back(mPresentation.replicatedCombatTarget(2, targetId));
            else mPresentation.appendMeleeTargets(targets);
            if ((targets.size() != 1 || targets.front().isEmpty()
                    || !world->getPlayer().interceptMeleeHit(strength, direction, targets.front()))
                && (!mNativeContainerCount || *mNativeContainerCount == 0))
                throw std::runtime_error("Traversal attack has no live native actor target");
        }
        else if (action == "shoot")
        {
            if (wm->isGuiMode() || !world->getPlayer().interceptRangedRelease(strength))
                throw std::runtime_error("Traversal ranged release requires game focus and the desktop input hook");
        }
        else if (action == "cast" || action == "castactor" || action == "castdoor" || action == "castcontainer" || action == "castat" || action == "castpredict")
        {
            if (mTraversalPendingSequence != sequence && mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            {
                mTraversalPendingSequence = sequence;
                mOutput << "{\"event\":\"traversal_cast_readiness\",\"sequence\":" << sequence
                    << ",\"gui\":" << (wm->isGuiMode() ? "true" : "false")
                    << ",\"source_supported\":" << (mPresentation.captureMagicUse(ESM::RefId::stringRefId(record), {}, {}) ? "true" : "false")
                    << ",\"source\":" << std::quoted(record) << "}\n";
                mOutput.flush();
                ++mEvidenceEvents;
            }
            MWWorld::Ptr target;
            if (action == "castat" || action == "castpredict")
            {
                target = mPresentation.replicatedCombatTarget(uint8_t(targetKind), targetId);
                if (target.isEmpty()) return;
            }
            if (action == "castactor")
            {
                std::vector<MWWorld::Ptr> targets;
                mPresentation.appendMeleeTargets(targets);
                if (targets.size() != 1 || targets.front().isEmpty())
                    throw std::runtime_error("Traversal cast has no unique native actor target");
                target = targets.front();
            }
            if (action == "castdoor")
            {
                target = world->getFocusObject();
                if (target.isEmpty() || target.getType() != ESM::Door::sRecordId)
                    throw std::runtime_error("Traversal cast has no focused door");
                if (!mPresentation.captureMagicUse(ESM::RefId::stringRefId(record), {}, target))
                    throw std::runtime_error("Traversal focused door has no authoritative magic capture");
            }
            if (action == "castcontainer")
            {
                target = world->getFocusObject();
                if (target.isEmpty() || target.getType() != ESM::Container::sRecordId)
                    throw std::runtime_error("Traversal cast has no focused container");
                if (!mPresentation.captureMagicUse(ESM::RefId::stringRefId(record), {}, target))
                    throw std::runtime_error("Traversal focused container has no authoritative magic capture");
            }
            // Joining/scene presentation may still be installing the normal
            // input hook. Keep this command pending until the desktop can act;
            // the external capture deadline bounds readiness retries.
            if (action == "castpredict" && mTraversalPredictedSequence != sequence)
            {
                const auto source = ESM::RefId::stringRefId(record);
                if (wm->isGuiMode() || !world->getPlayer().interceptMagicCast(false, source, {}, {})) return;
                // Exercise the stock controller's prediction/release hook pair.
                // Automation supplies the target and drives presentation explicitly.
                const auto* spell = world->getStore().get<ESM::Spell>().find(source);
                MWMechanics::CastSpell cast(world->getPlayerPtr(), {});
                cast.playSpellCastingEffects(spell);
                cast.playSpellCastingHands(spell->mEffects.mList);
                mTraversalPredictedSequence = sequence;
            }
            if ((action == "castactor" || action == "castdoor" || action == "castcontainer" || action == "castat" || action == "castpredict") && (wm->isGuiMode()
                    || !world->getPlayer().interceptMagicCast(true, ESM::RefId::stringRefId(record), {}, target)))
                return;
            if (action == "cast" && (wm->isGuiMode() || !world->getPlayer().interceptMagicCast(
                    true, ESM::RefId::stringRefId(record), {}, target)))
                return;
        }
        else if (action == "selectcontainer")
        {
            const auto id = *ContainerId::fromValue(targetId);
            const auto found = std::ranges::find(mTraversalContainers, id, &ReliableContainerInventoryBaseline::container);
            if (found == mTraversalContainers.end())
                throw std::runtime_error("Traversal selected container absent from committed baseline");
            mTraversalContainerSelection = id;
            mNativeContainerId = id;
            mNativeContainerStacks = found->stacks;
            mNativeContainerCount = 0;
            for (const auto& stack : found->stacks) *mNativeContainerCount += stack.count;
            mNativeContainerLock = found->lockLevel;
            mNativeContainerContact = found->contactRevision;
            writeNativeInventory("traversal_inventory");
        }
        else if (action == "open")
        {
            if (!mNativeContainerId) throw std::runtime_error("Traversal shared container not bound");
            auto ptr = placedContainer(*mNativeContainerId);
            std::vector<MWWorld::Ptr> targets;
            mPresentation.appendMeleeTargets(targets);
            const auto dead = [](const MWWorld::Ptr& actor) {
                return !actor.isEmpty() && actor.getClass().getCreatureStats(actor).isDead();
            };
            const auto corpse = std::ranges::find_if(targets, dead);
            if (corpse != targets.end() && std::ranges::count_if(targets, dead) == 1)
                ptr = *corpse;
            if (ptr.isEmpty()) throw std::runtime_error("Traversal shared container missing");
            if (ptr.getCellRef().isLocked())
                throw std::runtime_error("Traversal shared container is locked");
            wm->pushGuiMode(MWGui::GM_Container, ptr);
        }
        else if (action == "takeall")
        {
            if (!wm->containsMode(MWGui::GM_Container)) throw std::runtime_error("Traversal loot window not open");
            containerWindow()->getItemView()->update();
            if (containerWindow()->getItemView()->getModel()->getItemCount() == 0)
                throw std::runtime_error("Traversal corpse GUI has no inventory items");
            auto* button = containerWindow()->getWidget("TakeButton");
            button->eventMouseButtonClick(button);
        }
        else if (action == "put" || action == "take")
        {
            if (!wm->containsMode(MWGui::GM_Container))
                throw std::runtime_error("Traversal transfer requires loot window and record");
            const bool put = action == "put";
            const auto& stacks = put ? mNativePlayerStacks : mNativeContainerStacks;
            const auto id = MWWorld::inventoryRecordId(ESM::RefId::stringRefId(record));
            const auto stack = std::ranges::find_if(stacks, [&](const auto& s) { return s.prototypeId.value() == id; });
            if (stack == stacks.end()) throw std::runtime_error("Traversal transfer item missing");
            MWGui::ItemView* playerView = nullptr;
            wm->getInventoryWindow()->getWidget(playerView, "ItemView");
            auto* containerView = containerWindow()->getItemView();
            clickItem(put ? *playerView : *containerView, *stack);
            (put ? containerView : playerView)->eventBackgroundClicked();
        }
        else if (action == "journal")
        {
            wm->pushGuiMode(MWGui::GM_Journal);
        }
        else if (action == "encounterstatus")
        {
            auto* status = MyGUI::Gui::getInstance().findWidget<MyGUI::EditBox>("TES3MPEncounterStatus", false);
            if (!status || !wm->containsMode(MWGui::GM_Journal))
                throw std::runtime_error("Encounter status requires the live journal window");
            mOutput << "{\"event\":\"traversal_encounterstatus\",\"sequence\":" << sequence
                << ",\"visible\":" << (status->getVisible() ? "true" : "false")
                << ",\"text\":\"";
            for (unsigned char c : status->getCaption().asUTF8())
                if (c < 32) mOutput << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << unsigned(c) << std::dec;
                else { if (c == '"' || c == '\\') mOutput << '\\'; mOutput << char(c); }
            mOutput << "\"}\n";
            mOutput.flush(); ++mEvidenceEvents;
        }
        else if (action == "close")
        {
            if (wm->containsMode(MWGui::GM_Journal)) wm->removeGuiMode(MWGui::GM_Journal);
            if (wm->containsMode(MWGui::GM_Container)) wm->removeGuiMode(MWGui::GM_Container);
            if (wm->containsMode(MWGui::GM_Inventory)) wm->removeGuiMode(MWGui::GM_Inventory);
            if (wm->isConsoleMode()) wm->toggleConsole();
        }
        else if (action == "reconnect" || action == "disconnect" || action == "disconnectbrief")
        {
            mTraversalReconnectDelay = action == "disconnect" ? 60'000'000'000ull
                : action == "disconnectbrief" ? 8'000'000'000ull : 0;
            mReadyToDisconnect = true;
            mNextDisconnect = now;
        }
        else if (action == "quit")
        {
            mTraversalSequence = sequence;
            writeNativeTraversal(action);
            finish(true);
            return;
        }
        else if (action == "screenshot")
        {
            osg::ref_ptr<osg::Image> image = new osg::Image;
            osg::ref_ptr<osg::Image> guiImage = new osg::Image;
            osg::Camera* guiCamera = findGuiCamera(world->getPostProcessor());
            osg::ref_ptr<osg::Drawable> tempGuiDrw;
            osg::ref_ptr<GuiScreenshotCallback> guiCallback;
            if (guiCamera)
            {
                guiCallback = new GuiScreenshotCallback(guiImage);
                tempGuiDrw = new osg::Drawable;
                tempGuiDrw->setDrawCallback(guiCallback);
                tempGuiDrw->setCullingActive(false);
                tempGuiDrw->getOrCreateStateSet()->setRenderBinDetails(
                    100, "RenderBin", osg::StateSet::USE_RENDERBIN_DETAILS);
                guiCamera->addChild(tempGuiDrw);
            }
            world->screenshot(image, 1000, 700);
            if (guiCallback)
                guiCallback->wait();
            if (guiCamera && tempGuiDrw)
                guiCamera->removeChild(tempGuiDrw);
            const osg::Image& outImage = (guiImage->s() > 0 && guiImage->t() > 0) ? *guiImage : *image;
            const auto path = mTraversalControl.string() + "." + std::to_string(sequence) + ".png";
            if (!osgDB::writeImageFile(outImage, path))
                throw std::runtime_error("Traversal screenshot could not be written");
        }
        else if (action == "detect")
        {
            std::array<size_t, 3> counts{};
            for (size_t i = 0; i < counts.size(); ++i)
            {
                std::vector<MWWorld::Ptr> references;
                const auto type = i == 0 ? MWBase::World::Detect_Creature
                    : i == 1 ? MWBase::World::Detect_Key : MWBase::World::Detect_Enchantment;
                world->listDetectedReferences(world->getPlayerPtr(), references, type);
                counts[i] = references.size();
            }
            if (mOutput && mEvidenceEvents < MaximumEvidenceEvents)
            {
                const auto widgets = wm->getHud()->detectionMarkerCounts();
                mOutput << "{\"event\":\"traversal_detect_markers\",\"sequence\":" << sequence
                    << ",\"creatures\":" << counts[0] << ",\"keys\":" << counts[1]
                    << ",\"enchantments\":" << counts[2]
                    << ",\"widget_creatures\":" << widgets[2] << ",\"widget_keys\":" << widgets[1]
                    << ",\"widget_enchantments\":" << widgets[0] << "}\n";
                mOutput.flush();
                ++mEvidenceEvents;
            }
        }
        else if (action == "observe")
        {
            if (wm->containsMode(MWGui::GM_Container))
            {
                MWGui::ItemView* view = nullptr;
                wm->getInventoryWindow()->getWidget(view, "ItemView");
                if (!matches(*view, mNativePlayerStacks)
                    || !matches(*containerWindow()->getItemView(), mNativeContainerStacks))
                    throw std::runtime_error("Traversal GUI differs from committed inventory");
            }
        }
        else throw std::runtime_error("Unknown traversal control action");
        mTraversalSequence = sequence;
        writeNativeTraversal(action);
    }

    void DesktopAutomation::advanceNativeInventory(MonotonicInstant now)
    {
        constexpr uint64_t Second = 1'000'000'000;
        if (now.nanoseconds() - mStartedAt->nanoseconds() > 60 * Second)
        { writeNativeInventory("native_timeout"); finish(false); return; }
        if (!mNativePlayerCount || !mNativeContainerCount || !mNativeContainerId || mSnapshots == 0) return;
        const auto ptr = placedContainer(*mNativeContainerId);
        if (ptr.isEmpty()) throw std::runtime_error("Native evidence placed container missing");
        auto wm = MWBase::Environment::get().getWindowManager();
        if (!wm->containsMode(MWGui::GM_Container)) wm->pushGuiMode(MWGui::GM_Container, ptr);
        auto* container = containerWindow();
        auto* inventory = wm->getInventoryWindow();
        MWGui::ItemView* playerView = nullptr;
        inventory->getWidget(playerView, "ItemView");
        auto* containerView = container->getItemView();
        if (!container->isVisible() || !inventory->isVisible()
            || !matches(*playerView, mNativePlayerStacks) || !matches(*containerView, mNativeContainerStacks))
            throw std::runtime_error("Native GUI items/counts/charge/souls differ from committed baseline");
        const bool first = mRole == DesktopAutomationRole::NativePut || mRole == DesktopAutomationRole::NativeRecoverOne;
        const bool recovery = mRole == DesktopAutomationRole::NativeRecoverOne || mRole == DesktopAutomationRole::NativeRecoverTwo;
        const auto changeStage = [&](unsigned value) { mNativeStage = value; mNativeStageAt = now; };
        const auto submit = [&](bool put, CanonicalItemStack stack) {
            mNativeSelected = stack;
            mNativeSubmittedRevision = mNativeRevision;
            clickItem(put ? *playerView : *containerView, stack);
            if (put) containerView->eventBackgroundClicked();
            writeNativeInventory(put ? "native_gui_put_submitted" : "native_gui_take_submitted");
        };
        const auto held = [&]() {
            const auto found = std::ranges::find(mNativePlayerStacks, mNativeSelected->prototypeId, &CanonicalItemStack::prototypeId);
            if (found == mNativePlayerStacks.end()) throw std::runtime_error("Taken native item missing");
            auto stack = *found; stack.count = mNativeSelected->count; return stack;
        };
        if (mNativeStage == 0)
        {
            mNativeInitialCount = *mNativeContainerCount;
            if (recovery && mNativeInitialCount != 0) throw std::runtime_error("Restart refilled the chest");
            if (!recovery && first && mNativeInitialCount == 0) throw std::runtime_error("Chest has no initial loot");
            writeNativeInventory(recovery ? "native_gui_recovered" : first ? "native_gui_initial" : "native_gui_late_join");
            changeStage(1); return;
        }
        const auto age = now.nanoseconds() - mNativeStageAt->nanoseconds();
        if (!recovery)
        {
            if (first && mNativeStage == 1 && age >= Second)
            { submit(false, mNativeContainerStacks.front()); changeStage(2); return; }
            if (first && mNativeStage == 2 && mNativeRevision > mNativeSubmittedRevision)
            { writeNativeInventory("native_gui_first_take_observed"); changeStage(3); return; }
            if (first && mNativeStage == 3 && mSawPeer && age >= 3 * Second)
            { submit(true, held()); changeStage(4); return; }
            if (first && mNativeStage == 4 && mNativeRevision > mNativeSubmittedRevision)
            { writeNativeInventory("native_gui_put_observed"); changeStage(5); return; }
            if (!first && mNativeStage == 1 && *mNativeContainerCount > mNativeInitialCount)
            { writeNativeInventory("native_gui_put_observed"); changeStage(5); return; }
            if (!first && mNativeStage == 5 && age >= Second && !mNativeContainerStacks.empty())
            { submit(false, mNativeContainerStacks.front()); changeStage(6); return; }
            if (!first && mNativeStage == 6 && mNativeRevision > mNativeSubmittedRevision)
            { writeNativeInventory("native_gui_take_observed"); changeStage(5); return; }
            if (mNativeStage == 5 && mNativeContainerStacks.empty())
            {
                mNativeExpectedPlayer = mNativePlayerStacks;
                writeNativeInventory("native_gui_emptied"); changeStage(9);
                mReadyToDisconnect = true;
                mNextDisconnect = MonotonicInstant::fromNanoseconds(now.nanoseconds() + Second);
                return;
            }
            if (mNativeStage == 9 && mResumes == 1 && mNativeInventoryAfterResume && age >= 3 * Second)
            {
                if (mNativePlayerStacks != mNativeExpectedPlayer || !mNativeContainerStacks.empty())
                    throw std::runtime_error("Reconnect changed item identities or refilled loot");
                writeNativeInventory("native_gui_resumed"); finish(mPlayerIdentityStable && mSawPeer);
            }
        }
        else
        {
            if (!first && mNativeStage == 1 && mSawPeer && age >= 2 * Second)
            {
                const auto shirt = MWWorld::inventoryRecordId(ESM::RefId::stringRefId("common_shirt_01"));
                const auto item = std::ranges::find_if(mNativePlayerStacks, [&](const auto& s) { return s.prototypeId.value() != shirt; });
                if (item == mNativePlayerStacks.end()) throw std::runtime_error("Recovered loot missing");
                submit(true, *item); changeStage(2); return;
            }
            if (first && mNativeStage == 1 && !mNativeContainerStacks.empty())
            { writeNativeInventory("native_gui_put_observed"); changeStage(2); return; }
            if (!first && mNativeStage == 2 && mNativeRevision > mNativeSubmittedRevision)
            { writeNativeInventory("native_gui_put_observed"); changeStage(3); return; }
            if (first && mNativeStage == 2 && age >= Second)
            { submit(false, mNativeContainerStacks.front()); changeStage(3); return; }
            if (mNativeStage == 3 && mNativeContainerStacks.empty() && mNativeRevision > mNativeSubmittedRevision)
            { writeNativeInventory("native_gui_take_observed"); changeStage(9); return; }
            if (mNativeStage == 9 && age >= 2 * Second)
            { writeNativeInventory("native_gui_restart_continuation"); finish(mPlayerIdentityStable && mSawPeer); }
        }
    }
}
