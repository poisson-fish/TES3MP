#include "inventorystore.hpp"

#include "../mwscript/itemlocals.hpp"

#include <algorithm>
#include <iterator>

#include <components/esm3/inventorystate.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/windowmanager.hpp"

#include "../mwmechanics/actorutil.hpp"
#include "../mwmechanics/npcstats.hpp"
#include "../mwmechanics/weapontype.hpp"

#include "class.hpp"
#include "esmstore.hpp"
#include "manualref.hpp"
#include "inventoryitem.hpp"

void MWWorld::InventoryStore::copySlots(const InventoryStore& store)
{
    for (const MWWorld::ContainerStoreIterator& it : store.mSlots)
    {
        const std::ptrdiff_t distance = store.index(it);
        if (distance == -1)
        {
            mSlots.push_back(end());
            continue;
        }
        ContainerStoreIterator slot = begin();
        std::advance(slot, distance);
        mSlots.push_back(slot);
    }
}

void MWWorld::InventoryStore::initSlots(TSlots& slots)
{
    slots.reserve(Slots);
    for (int i = 0; i < Slots; ++i)
        slots.push_back(end());
}

void MWWorld::InventoryStore::storeEquipmentState(
    const MWWorld::LiveCellRefBase& ref, size_t index, ESM::InventoryState& inventory) const
{
    MWWorld::ContainerStore::storeEquipmentState(ref, index, inventory);

    for (int32_t i = 0; i < MWWorld::InventoryStore::Slots; ++i)
    {
        if (mSlots[i].getType() != -1 && mSlots[i]->getBase() == &ref)
            inventory.mEquipmentSlots[static_cast<uint32_t>(index)] = i;
    }
}

void MWWorld::InventoryStore::readEquipmentState(
    const MWWorld::ContainerStoreIterator& iter, size_t index, const ESM::InventoryState& inventory)
{
    MWWorld::ContainerStore::readEquipmentState(iter, index, inventory);

    auto found = inventory.mEquipmentSlots.find(static_cast<uint32_t>(index));
    if (found != inventory.mEquipmentSlots.end())
    {
        if (found->second < 0 || found->second >= MWWorld::InventoryStore::Slots)
            throw std::runtime_error("Invalid slot index in inventory state");

        // make sure the item can actually be equipped in this slot
        int32_t slot = found->second;
        std::pair<std::vector<int>, bool> allowedSlots = iter->getClass().getEquipmentSlots(*iter);
        if (!allowedSlots.first.size())
            return;
        if (std::find(allowedSlots.first.begin(), allowedSlots.first.end(), slot) == allowedSlots.first.end())
            slot = allowedSlots.first.front();

        // unstack if required
        if (!allowedSlots.second && iter->getCellRef().getCount() > 1)
        {
            int count = iter->getCellRef().getCount(false);
            MWWorld::ContainerStoreIterator newIter = addNewStack(*iter, count > 0 ? 1 : -1);
            iter->getCellRef().setCount(subtractItems(count, 1));
            mSlots[slot] = newIter;
        }
        else
            mSlots[slot] = iter;
    }
}

MWWorld::InventoryStore::InventoryStore()
{
    initSlots(mSlots);
}

MWWorld::InventoryStore::InventoryStore(const MWWorld::InventoryStore& store)
    : ContainerStore(store)
    , mInventoryListener(store.mInventoryListener)
    , mUpdatesEnabled(store.mUpdatesEnabled)
    , mFirstAutoEquip(store.mFirstAutoEquip)
{
    copySlots(store);
}

MWWorld::InventoryStore::InventoryStore(MWWorld::InventoryStore&& store)
{
    *this = std::move(store);
}

MWWorld::InventoryStore& MWWorld::InventoryStore::operator=(const InventoryStore& store)
{
    if (this == &store)
        return *this;
    ContainerStore::operator=(store);
    mInventoryListener = store.mInventoryListener;
    mUpdatesEnabled = store.mUpdatesEnabled;
    mFirstAutoEquip = store.mFirstAutoEquip;
    mSlots.clear();
    copySlots(store);
    return *this;
}

MWWorld::InventoryStore& MWWorld::InventoryStore::operator=(InventoryStore&& store)
{
    mInventoryListener = store.mInventoryListener;
    mUpdatesEnabled = store.mUpdatesEnabled;
    mFirstAutoEquip = store.mFirstAutoEquip;
    mSlots.clear();
    std::array<std::ptrdiff_t, Slots> distances;
    for (int i = 0; i < Slots; ++i)
    {
        distances[i] = store.index(store.mSlots[i]);
    }
    ContainerStore::operator=(std::move(store));
    for (int i = 0; i < Slots; ++i)
    {
        if (distances[i] == -1)
            mSlots.push_back(end());
        else
            std::advance(mSlots.emplace_back(begin()), distances[i]);
    }
    return *this;
}

MWWorld::ContainerStoreIterator MWWorld::InventoryStore::add(
    const ConstPtr& itemPtr, int count, bool allowAutoEquip, bool resolve)
{
    const MWWorld::ContainerStoreIterator& retVal
        = MWWorld::ContainerStore::add(itemPtr, count, allowAutoEquip, resolve);

    // Auto-equip items if an armor/clothing item is added, but not for the player nor werewolves
    const Ptr& actor = getPtr();
    if (allowAutoEquip && actor != MWMechanics::getPlayer() && actor.getClass().isNpc()
        && !actor.getClass().getNpcStats(actor).isWerewolf())
    {
        auto type = itemPtr.getType();
        if (type == ESM::Armor::sRecordId || type == ESM::Clothing::sRecordId)
            autoEquip();
    }

    if (mListener)
        mListener->itemAdded(*retVal, count);
    MWBase::Environment::get().getWindowManager()->inventoryUpdated(actor);

    return retVal;
}

void MWWorld::InventoryStore::equip(int slot, const ContainerStoreIterator& iterator)
{
    equip(slot, iterator, stockEquipmentContext());
}

MWWorld::InventoryStoreEquipmentContext MWWorld::InventoryStore::stockEquipmentContext()
{
    return { stockStackContext(), getPtr(), MWMechanics::getPlayer(),
        [this](const Ptr& item, const ESM::RefId&) {
            MWScript::unequipItemLocals(item, MWScript::stockItemLocalsContext(getPtr(), MWMechanics::getPlayer()));
        },
        [this](const Ptr&) { fireEquipmentChangedEvent(); } };
}

void MWWorld::InventoryStore::equip(
    int slot, const ContainerStoreIterator& iterator, const InventoryStoreEquipmentContext& context)
{
    if (!context.mEquipmentChanged || !context.mUnsetOnPCEquip)
        throw std::logic_error("Equipment requires explicit effect consumers");
    if (iterator == end())
        throw std::runtime_error("can't equip end() iterator, use unequip function instead");

    if (slot < 0 || slot >= static_cast<int>(mSlots.size()))
        throw std::runtime_error("slot number out of range");

    if (iterator.getContainerStore() != this)
        throw std::runtime_error("attempt to equip an item that is not in the inventory");

    std::pair<std::vector<int>, bool> slots;

    slots = iterator->getClass().getEquipmentSlots(*iterator);

    if (std::find(slots.first.begin(), slots.first.end(), slot) == slots.first.end())
        throw std::runtime_error("invalid slot");

    if (mSlots[slot] != end())
        unequipSlot(slot, context);

    // unstack item pointed to by iterator if required
    if (iterator != end() && !slots.second
        && iterator->getCellRef().getCount() > 1) // if slots.second is true, item can stay stacked when equipped
    {
        unstack(*iterator, 1, context.mStack);
    }

    mSlots[slot] = iterator;

    flagAsModified();

    if (mUpdatesEnabled)
        context.mEquipmentChanged(context.mActor);
}

void MWWorld::InventoryStore::unequipAll()
{
    mUpdatesEnabled = false;
    for (int slot = 0; slot < MWWorld::InventoryStore::Slots; ++slot)
        unequipSlot(slot);

    mUpdatesEnabled = true;

    fireEquipmentChangedEvent();
}

MWWorld::ContainerStoreIterator MWWorld::InventoryStore::getSlot(int slot)
{
    return findSlot(slot);
}

MWWorld::ConstContainerStoreIterator MWWorld::InventoryStore::getSlot(int slot) const
{
    return findSlot(slot);
}

MWWorld::ContainerStoreIterator MWWorld::InventoryStore::findSlot(int slot) const
{
    if (slot < 0 || slot >= static_cast<int>(mSlots.size()))
        throw std::runtime_error("slot number out of range");

    if (mSlots[slot] == end())
        return mSlots[slot];

    // NOTE: mSlots[slot]->getRefData().getCount() can be zero if the item is marked
    // for removal by a Lua script, but the removal action is not yet processed.
    // The item will be automatically unequiped in the current frame.

    return mSlots[slot];
}

MWWorld::InventoryStoreAutoEquipContext MWWorld::InventoryStore::stockAutoEquipContext()
{
    const Ptr& actor = getPtr();
    const bool npc = actor.getClass().isNpc();
    return { *MWBase::Environment::get().getESMStore(), npc, npc ? 0 : actor.getClass().getServices(actor),
        [actor](ESM::RefId skill) { return actor.getClass().getSkill(actor, skill); },
        [actor](const ConstPtr& item) { return item.getClass().getSkillAdjustedArmorRating(item, actor); },
        [actor](const ConstPtr& item) { return item.getClass().canBeEquipped(item, actor).first != 0; },
        [this](const Ptr& item) { unstack(item); },
        [this] { fireEquipmentChangedEvent(); } };
}

void MWWorld::InventoryStore::autoEquipWeapon(TSlots& slots, const InventoryStoreAutoEquipContext& context)
{
    if (!context.mActorIsNpc)
    {
        // In original game creatures do not autoequip weapon, but we need it for weapon sheathing.
        // The only case when the difference is noticable - when this creature sells weapon.
        // So just disable weapon autoequipping for creatures which sells weapon.
        int services = context.mCreatureServices;
        bool sellsWeapon = services & (ESM::NPC::Weapon | ESM::NPC::MagicItems);
        if (sellsWeapon)
            return;
    }

    static const ESM::RefId weaponSkills[] = {
        ESM::Skill::LongBlade,
        ESM::Skill::Axe,
        ESM::Skill::Spear,
        ESM::Skill::ShortBlade,
        ESM::Skill::Marksman,
        ESM::Skill::BluntWeapon,
    };
    const size_t weaponSkillsLength = sizeof(weaponSkills) / sizeof(weaponSkills[0]);

    bool weaponSkillVisited[weaponSkillsLength] = { false };

    // give arrows/bolt with max damage by default
    int arrowMax = 0;
    int boltMax = 0;
    ContainerStoreIterator arrow(end());
    ContainerStoreIterator bolt(end());

    // rate ammo
    for (ContainerStoreIterator iter(begin(ContainerStore::Type_Weapon)); iter != end(); ++iter)
    {
        const ESM::Weapon* esmWeapon = iter->get<ESM::Weapon>()->mBase;

        if (esmWeapon->mData.mType == ESM::Weapon::Arrow)
        {
            if (esmWeapon->mData.mChop[1] >= arrowMax)
            {
                arrowMax = esmWeapon->mData.mChop[1];
                arrow = iter;
            }
        }
        else if (esmWeapon->mData.mType == ESM::Weapon::Bolt)
        {
            if (esmWeapon->mData.mChop[1] >= boltMax)
            {
                boltMax = esmWeapon->mData.mChop[1];
                bolt = iter;
            }
        }
    }

    // rate weapon
    for (int i = 0; i < static_cast<int>(weaponSkillsLength); ++i)
    {
        float max = 0;
        int maxWeaponSkill = -1;

        for (int j = 0; j < static_cast<int>(weaponSkillsLength); ++j)
        {
            float skillValue = context.mSkill(weaponSkills[j]);
            if (skillValue > max && !weaponSkillVisited[j])
            {
                max = skillValue;
                maxWeaponSkill = j;
            }
        }

        if (maxWeaponSkill == -1)
            break;

        max = 0;
        ContainerStoreIterator weapon(end());

        for (ContainerStoreIterator iter(begin(ContainerStore::Type_Weapon)); iter != end(); ++iter)
        {
            const ESM::Weapon* esmWeapon = iter->get<ESM::Weapon>()->mBase;

            if (MWMechanics::getWeaponType(esmWeapon->mData.mType)->mWeaponClass == ESM::WeaponType::Ammo)
                continue;

            if (iter->getClass().getEquipmentSkill(*iter) == weaponSkills[maxWeaponSkill])
            {
                if (esmWeapon->mData.mChop[1] >= max)
                {
                    max = esmWeapon->mData.mChop[1];
                    weapon = iter;
                }

                if (esmWeapon->mData.mSlash[1] >= max)
                {
                    max = esmWeapon->mData.mSlash[1];
                    weapon = iter;
                }

                if (esmWeapon->mData.mThrust[1] >= max)
                {
                    max = esmWeapon->mData.mThrust[1];
                    weapon = iter;
                }
            }
        }

        if (weapon != end() && context.mCanEquip(*weapon))
        {
            // Do not equip ranged weapons, if there is no suitable ammo
            bool hasAmmo = true;
            const MWWorld::LiveCellRef<ESM::Weapon>* ref = weapon->get<ESM::Weapon>();
            int type = ref->mBase->mData.mType;
            int ammotype = MWMechanics::getWeaponType(type)->mAmmoType;
            if (ammotype == ESM::Weapon::Arrow)
            {
                if (arrow == end())
                    hasAmmo = false;
                else
                    slots[Slot_Ammunition] = arrow;
            }
            else if (ammotype == ESM::Weapon::Bolt)
            {
                if (bolt == end())
                    hasAmmo = false;
                else
                    slots[Slot_Ammunition] = bolt;
            }

            if (hasAmmo)
            {
                std::pair<std::vector<int>, bool> itemsSlots = weapon->getClass().getEquipmentSlots(*weapon);

                if (!itemsSlots.first.empty())
                {
                    if (!itemsSlots.second)
                    {
                        if (weapon->getCellRef().getCount() > 1)
                        {
                            context.mUnstack(*weapon);
                        }
                    }

                    int slot = itemsSlots.first.front();
                    slots[slot] = weapon;

                    if (ammotype == ESM::Weapon::None)
                        slots[Slot_Ammunition] = end();
                }

                break;
            }
        }

        weaponSkillVisited[maxWeaponSkill] = true;
    }
}

void MWWorld::InventoryStore::autoEquipArmor(TSlots& slots, const InventoryStoreAutoEquipContext& context)
{
    // Creatures only want shields and don't benefit from armor rating or unarmored skill
    const bool actorIsNpc = context.mActorIsNpc;

    int equipmentTypes = ContainerStore::Type_Armor;
    float unarmoredRating = 0.f;
    if (actorIsNpc)
    {
        equipmentTypes |= ContainerStore::Type_Clothing;
        const auto& store = context.mStore.get<ESM::GameSetting>();
        const float fUnarmoredBase1 = store.find("fUnarmoredBase1")->mValue.getFloat();
        const float fUnarmoredBase2 = store.find("fUnarmoredBase2")->mValue.getFloat();
        const float unarmoredSkill = context.mSkill(ESM::Skill::Unarmored);
        unarmoredRating = (fUnarmoredBase1 * unarmoredSkill) * (fUnarmoredBase2 * unarmoredSkill);
        unarmoredRating = std::max(unarmoredRating, 0.f);
    }

    for (ContainerStoreIterator iter(begin(equipmentTypes)); iter != end(); ++iter)
    {
        Ptr test = *iter;
        const MWWorld::Class& testCls = test.getClass();
        const bool isArmor = iter.getType() == ContainerStore::Type_Armor;

        // Discard armor that is worse than unarmored for NPCs and non-shields for creatures
        if (isArmor)
        {
            if (actorIsNpc)
            {
                if (context.mArmorRating(test) <= unarmoredRating)
                    continue;
            }
            else
            {
                if (test.get<ESM::Armor>()->mBase->mData.mType != ESM::Armor::Shield)
                    continue;
            }
        }

        // Don't equip the item if it cannot be equipped
        if (!context.mCanEquip(test))
            continue;

        const auto [itemSlots, canStack] = testCls.getEquipmentSlots(test);

        // checking if current item pointed by iter can be equipped
        for (const int slot : itemSlots)
        {
            // check if slot may require swapping if current item is more valuable
            if (slots.at(slot) != end())
            {
                Ptr old = *slots.at(slot);
                const MWWorld::Class& oldCls = old.getClass();
                unsigned int oldType = old.getType();

                if (!isArmor)
                {
                    // Armor should replace clothing and weapons, but clothing should only replace clothing
                    if (oldType != ESM::Clothing::sRecordId)
                        continue;

                    // If the left ring slot is filled, don't swap if the right ring is cheaper
                    if (slot == Slot_LeftRing)
                    {
                        if (slots.at(Slot_RightRing) == end())
                            continue;

                        Ptr rightRing = *slots.at(Slot_RightRing);
                        if (rightRing.getClass().getValue(rightRing) <= oldCls.getValue(old))
                            continue;
                    }

                    if (testCls.getValue(test) <= oldCls.getValue(old))
                        continue;
                }
                else if (oldType == ESM::Armor::sRecordId)
                {
                    const int32_t oldArmorType = old.get<ESM::Armor>()->mBase->mData.mType;
                    const int32_t newArmorType = test.get<ESM::Armor>()->mBase->mData.mType;
                    if (oldArmorType == newArmorType)
                    {
                        // For NPCs, compare armor rating; for creatures, compare condition
                        if (actorIsNpc)
                        {
                            const float rating = context.mArmorRating(test);
                            const float oldRating = context.mArmorRating(old);
                            if (rating <= oldRating)
                                continue;
                        }
                        else
                        {
                            if (testCls.getItemHealth(test) <= oldCls.getItemHealth(old))
                                continue;
                        }
                    }
                    else if (oldArmorType < newArmorType)
                        continue;
                }
            }

            // unstack the item if required
            if (!canStack && test.getCellRef().getCount() > 1)
            {
                context.mUnstack(test);
            }

            // if we are here it means item can be equipped or swapped
            slots[slot] = iter;
            break;
        }
    }
}

void MWWorld::InventoryStore::autoEquip()
{
    autoEquip(stockAutoEquipContext());
}

void MWWorld::InventoryStore::autoEquip(const InventoryStoreAutoEquipContext& context)
{
    if (!context.mSkill || !context.mArmorRating || !context.mCanEquip || !context.mUnstack
        || !context.mEquipmentChanged)
        throw std::logic_error("Auto equipment requires explicit actor and effect services");
    TSlots slots;
    initSlots(slots);

    // Disable model update during auto-equip
    mUpdatesEnabled = false;

    // Autoequip clothing, armor and weapons.
    // Equipping lights is handled in Actors::updateEquippedLight based on environment light.
    // Restore update delivery even when a caller rejects unsupported effects.
    try
    {
        autoEquipWeapon(slots, context);
        autoEquipArmor(slots, context);
    }
    catch (...)
    {
        mUpdatesEnabled = true;
        throw;
    }

    bool changed = false;

    for (std::size_t i = 0; i < slots.size(); ++i)
    {
        if (slots[i] != mSlots[i])
        {
            changed = true;
            break;
        }
    }
    mUpdatesEnabled = true;

    if (changed)
    {
        mSlots.swap(slots);
        context.mEquipmentChanged();
        flagAsModified();
    }
}

MWWorld::ContainerStoreIterator MWWorld::InventoryStore::getPreferredShield()
{
    TSlots slots;
    initSlots(slots);
    autoEquipArmor(slots, stockAutoEquipContext());
    return slots[Slot_CarriedLeft];
}

bool MWWorld::InventoryStore::stacks(const ConstPtr& ptr1, const ConstPtr& ptr2, const ESMStore& store) const
{
    bool canStack = MWWorld::ContainerStore::stacks(ptr1, ptr2, store);
    if (!canStack)
        return false;

    // don't stack if either item is currently equipped
    for (TSlots::const_iterator iter(mSlots.begin()); iter != mSlots.end(); ++iter)
    {
        if (*iter != end() && (ptr1 == **iter || ptr2 == **iter))
        {
            bool stackWhenEquipped = (*iter)->getClass().getEquipmentSlots(**iter).second;
            if (!stackWhenEquipped)
                return false;
        }
    }

    return true;
}

int MWWorld::InventoryStore::remove(const Ptr& item, int count, bool equipReplacement, bool resolve)
{
    int retCount = ContainerStore::remove(item, count, equipReplacement, resolve);

    const bool wasEquipped = unequipRemovedItem(item, stockEquipmentContext());

    // If an armor/clothing item is removed, try to find a replacement,
    // but not for the player nor werewolves, and not if the RemoveItem script command
    // was used (equipReplacement is false)
    const Ptr& actor = getPtr();
    if (equipReplacement && wasEquipped && (actor != MWMechanics::getPlayer()) && actor.getClass().isNpc()
        && !actor.getClass().getNpcStats(actor).isWerewolf())
    {
        auto type = item.getType();
        if (type == ESM::Armor::sRecordId || type == ESM::Clothing::sRecordId)
            autoEquip();
    }

    if (mListener)
        mListener->itemRemoved(item, retCount);
    MWBase::Environment::get().getWindowManager()->inventoryUpdated(actor);

    return retCount;
}

bool MWWorld::InventoryStore::unequipRemovedItem(const Ptr& item, const InventoryStoreEquipmentContext& context)
{
    if (!item.getCellRef().getCount())
    {
        for (int slot = 0; slot < MWWorld::InventoryStore::Slots; ++slot)
        {
            if (mSlots[slot] == end())
                continue;

            if (*mSlots[slot] == item)
            {
                unequipSlot(slot, context);
                return true;
            }
        }
    }

    return false;
}

void MWWorld::InventoryStore::applyAuthoritativeAppearance(std::span<const std::pair<int, ESM::RefId>> equipment,
    const ESMStore& content, LocalScripts& scripts, WorldModel& world)
{
    if (equipment.size() > Slots) throw std::invalid_argument("Remote appearance exceeds slot budget");
    std::vector<ManualRef> items;
    items.reserve(equipment.size());
    std::array<bool, Slots> occupied{};
    bool unchanged = isResolved() && static_cast<size_t>(std::distance(begin(), end())) == equipment.size();
    for (const auto& [slot, record] : equipment)
    {
        if (slot < 0 || slot >= Slots || occupied[slot])
            throw std::invalid_argument("Remote appearance has an invalid or repeated slot");
        occupied[slot] = true;
        const auto item = items.emplace_back(content, record).getPtr();
        const auto allowed = item.getClass().getEquipmentSlots(item);
        const auto itemRecord = inventoryItemRecord(content, record);
        if (std::ranges::find(allowed.first, slot) == allowed.first.end()
            || (!item.getClass().getScript(item).empty() && !passiveScriptedItem(item)
                && !(scriptedRangedItem(itemRecord)
                    && (slot == Slot_CarriedRight || slot == Slot_Ammunition)))
            || (!item.getClass().getEnchantment(item).empty()
                && !itemRecord.mWhenUsed && !itemRecord.mConstant
                && !itemRecord.mStrikeOnly && !itemRecord.mProjectileCastOnce))
            throw std::invalid_argument("Remote appearance has an unsupported record or slot");
        const auto current = getSlot(slot);
        if (current == end() || current->getCellRef().getRefId() != record || current->getCellRef().getCount() != 1)
            unchanged = false;
    }
    for (int slot = 0; slot < Slots; ++slot)
        if (!occupied[slot] && getSlot(slot) != end()) unchanged = false;
    if (unchanged) return;

    std::vector<std::pair<int, Ptr>> slots;
    slots.reserve(equipment.size());
    clearAuthoritative(scripts);
    for (size_t i = 0; i < equipment.size(); ++i)
        slots.emplace_back(equipment[i].first, *addAuthoritative(items[i].getPtr(), 1, world));
    applyAuthoritativeEquipment(slots, &content);
}

void MWWorld::InventoryStore::applyAuthoritativeEquipment(
    std::span<const std::pair<int, Ptr>> equipment, const ESMStore* content)
{
    if (equipment.size() > Slots) throw std::invalid_argument("Remote equipment exceeds slot budget");
    TSlots slots;
    initSlots(slots);
    for (const auto& [slot, item] : equipment)
    {
        const auto itemRecord = content ? std::optional(inventoryItemRecord(*content, item.getCellRef().getRefId()))
            : std::optional<InventoryItemRecord>{};
        if (slot < 0 || slot >= Slots || !item.hasLiveReference() || item.getContainerStore() != this
            || slots[slot] != end()
            || (!item.getClass().getScript(item).empty() && !passiveScriptedItem(item)
                && !(itemRecord && scriptedRangedItem(*itemRecord)
                    && (slot == Slot_CarriedRight || slot == Slot_Ammunition)))
            || (!item.getClass().getEnchantment(item).empty()
                && (!itemRecord || (!itemRecord->mWhenUsed && !itemRecord->mConstant
                    && !itemRecord->mStrikeOnly && !itemRecord->mProjectileCastOnce))))
            throw std::invalid_argument("Remote equipment has invalid ownership, slot or unsupported effects");
        const auto allowed = item.getClass().getEquipmentSlots(item);
        if (std::ranges::find(allowed.first, slot) == allowed.first.end() || item.getCellRef().getCount() < 1
            || (!allowed.second && item.getCellRef().getCount() != 1))
            throw std::invalid_argument("Remote equipment needs an unsupported slot or local split");
        auto it = begin();
        for (; it != end() && *it != item; ++it) {}
        if (it == end() || std::ranges::find(slots, it) != slots.end())
            throw std::invalid_argument("Remote equipment item missing or reused");
        slots[slot] = it;
    }
    mSlots.swap(slots);
    flagAsModified();
    fireEquipmentChangedEvent();
}

MWWorld::ContainerStoreIterator MWWorld::InventoryStore::unequipSlot(int slot, bool applyUpdates)
{
    return unequipSlot(slot, stockEquipmentContext(), applyUpdates);
}

MWWorld::ContainerStoreIterator MWWorld::InventoryStore::unequipSlot(
    int slot, const InventoryStoreEquipmentContext& context, bool applyUpdates)
{
    if (!context.mEquipmentChanged || !context.mUnsetOnPCEquip)
        throw std::logic_error("Equipment requires explicit effect consumers");
    if (slot < 0 || slot >= static_cast<int>(mSlots.size()))
        throw std::runtime_error("slot number out of range");

    ContainerStoreIterator it = mSlots[slot];

    if (it != end())
    {
        ContainerStoreIterator retval = it;

        // empty this slot
        mSlots[slot] = end();

        if (it->getCellRef().getCount())
        {
            retval = restack(*it, context.mStack);

            if (context.mActor == context.mPlayer)
            {
                // Unset OnPCEquip Variable on item's script, if it has a script with that variable declared
                const ESM::RefId& script = it->getClass().getScript(*it);
                if (!script.empty())
                    context.mUnsetOnPCEquip(*it, script);
            }

            if ((mSelectedEnchantItem != end()) && (mSelectedEnchantItem == it))
            {
                mSelectedEnchantItem = end();
            }
        }

        if (applyUpdates && mUpdatesEnabled)
        {
            context.mEquipmentChanged(context.mActor);
        }

        return retval;
    }

    return it;
}

MWWorld::ContainerStoreIterator MWWorld::InventoryStore::unequipItem(const MWWorld::Ptr& item)
{
    for (int slot = 0; slot < MWWorld::InventoryStore::Slots; ++slot)
    {
        MWWorld::ContainerStoreIterator equipped = getSlot(slot);
        if (equipped != end() && *equipped == item)
            return unequipSlot(slot);
    }

    throw std::runtime_error("attempt to unequip an item that is not currently equipped");
}

MWWorld::ContainerStoreIterator MWWorld::InventoryStore::unequipItemQuantity(const Ptr& item, int count)
{
    if (!isEquipped(item))
        throw std::runtime_error("attempt to unequip an item that is not currently equipped");
    if (count <= 0)
        throw std::runtime_error("attempt to unequip nothing (count <= 0)");
    if (count > item.getCellRef().getCount())
        throw std::runtime_error("attempt to unequip more items than equipped");

    if (count == item.getCellRef().getCount())
        return unequipItem(item);

    // Move items to an existing stack if possible, otherwise split count items out into a new stack.
    // Moving counts manually here, since ContainerStore's restack can't target unequipped stacks.
    for (MWWorld::ContainerStoreIterator iter(begin()); iter != end(); ++iter)
    {
        if (stacks(*iter, item) && !isEquipped(*iter))
        {
            iter->getCellRef().setCount(addItems(iter->getCellRef().getCount(false), count));
            item.getCellRef().setCount(subtractItems(item.getCellRef().getCount(false), count));
            return iter;
        }
    }

    return unstack(item, item.getCellRef().getCount() - count);
}

MWWorld::InventoryStoreListener* MWWorld::InventoryStore::getInvListener() const
{
    return mInventoryListener;
}

void MWWorld::InventoryStore::setInvListener(InventoryStoreListener* listener)
{
    mInventoryListener = listener;
}

void MWWorld::InventoryStore::fireEquipmentChangedEvent()
{
    if (!mUpdatesEnabled)
        return;
    if (mInventoryListener)
        mInventoryListener->equipmentChanged();

    // if player, update inventory window
    /*
    if (mActor == MWMechanics::getPlayer())
    {
        MWBase::Environment::get().getWindowManager()->getInventoryWindow()->updateItemView();
    }
    */
}

void MWWorld::InventoryStore::clear()
{
    mSlots.clear();
    initSlots(mSlots);
    ContainerStore::clear();
}

bool MWWorld::InventoryStore::isEquipped(const MWWorld::ConstPtr& item)
{
    for (int i = 0; i < MWWorld::InventoryStore::Slots; ++i)
    {
        if (getSlot(i) != end() && *getSlot(i) == item)
            return true;
    }
    return false;
}

bool MWWorld::InventoryStore::isEquipped(const ESM::RefId& id)
{
    for (int i = 0; i < MWWorld::InventoryStore::Slots; ++i)
    {
        if (getSlot(i) != end() && getSlot(i)->getCellRef().getRefId() == id)
            return true;
    }
    return false;
}

bool MWWorld::InventoryStore::isFirstEquip()
{
    bool first = mFirstAutoEquip;
    mFirstAutoEquip = false;
    return first;
}
