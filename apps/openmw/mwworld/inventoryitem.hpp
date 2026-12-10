#ifndef OPENMW_MWWORLD_INVENTORYITEM_HPP
#define OPENMW_MWWORLD_INVENTORYITEM_HPP

#include "containerstore.hpp"
#include "equipmentslots.hpp"
#include "esmstore.hpp"
#include <components/esm3/loadench.hpp>
#include <components/esm3/loadweap.hpp>

namespace MWWorld
{
    // Shared dispatch for the TES3 types accepted by ContainerStore. No manual
    // gameplay catalog and no network types enter the engine.
    template<class F> decltype(auto) visitInventoryRecord(const ESMStore& store, ESM::RefId id, F&& f)
    {
        switch (store.find(id))
        {
#define INVENTORY_CASE(T) case ESM::T::sRecordId: return f(*store.get<ESM::T>().find(id));
            INVENTORY_CASE(Potion) INVENTORY_CASE(Apparatus) INVENTORY_CASE(Armor)
            INVENTORY_CASE(Book) INVENTORY_CASE(Clothing) INVENTORY_CASE(Ingredient)
            INVENTORY_CASE(Light) INVENTORY_CASE(Lockpick) INVENTORY_CASE(Miscellaneous)
            INVENTORY_CASE(Probe) INVENTORY_CASE(Repair) INVENTORY_CASE(Weapon)
#undef INVENTORY_CASE
            default: throw std::invalid_argument("Record is not a supported inventory item");
        }
    }
    struct InventoryItemRecord
    {
        unsigned int mType;
        const void* mBase;
        ESM::RefId mScript, mEnchant;
        EquipmentSlots mSlots;
        bool mStrikeOnly = false;
        bool mConstant = false;
        bool mWhenUsed = false;
        bool mProjectileCastOnce = false;
    };
    inline InventoryItemRecord inventoryItemRecord(const ESMStore& store, ESM::RefId id)
    {
        auto result = visitInventoryRecord(store, id, [](const auto& base) {
            using T = std::remove_cvref_t<decltype(base)>;
            InventoryItemRecord result{T::sRecordId, &base, base.mScript, {}, equipmentSlots(base)};
            if constexpr (requires { base.mEnchant; }) result.mEnchant = base.mEnchant;
            return result;
        });
        if (result.mType == ESM::Weapon::sRecordId && !result.mEnchant.empty())
        {
            const auto* enchantment = store.get<ESM::Enchantment>().search(result.mEnchant);
            result.mStrikeOnly = enchantment && enchantment->mData.mType == ESM::Enchantment::WhenStrikes;
            const auto type = static_cast<const ESM::Weapon*>(result.mBase)->mData.mType;
            result.mProjectileCastOnce = enchantment && enchantment->mData.mType == ESM::Enchantment::CastOnce
                && (type == ESM::Weapon::MarksmanThrown || type == ESM::Weapon::Arrow || type == ESM::Weapon::Bolt);
        }
        if (!result.mEnchant.empty())
        {
            const auto* enchantment = store.get<ESM::Enchantment>().search(result.mEnchant);
            result.mConstant = enchantment && enchantment->mData.mType == ESM::Enchantment::ConstantEffect;
            result.mWhenUsed = enchantment && enchantment->mData.mType == ESM::Enchantment::WhenUsed;
        }
        return result;
    }
    inline bool scriptedRangedItem(const InventoryItemRecord& record)
    {
        if (record.mType != ESM::Weapon::sRecordId || record.mScript.empty()) return false;
        const auto type = static_cast<const ESM::Weapon*>(record.mBase)->mData.mType;
        return type >= ESM::Weapon::MarksmanBow && type <= ESM::Weapon::Bolt;
    }
    inline bool passiveScriptedItem(const InventoryItemRecord& record)
    {
        return (record.mType == ESM::Clothing::sRecordId
                && record.mScript == ESM::RefId::stringRefId("CharGen_ring_keley"))
            || (record.mType == ESM::Book::sRecordId
                && record.mScript == ESM::RefId::stringRefId("CharGenStatsSheet"))
            || (record.mType == ESM::Weapon::sRecordId
                && record.mScript == ESM::RefId::stringRefId("CharGenDagger"))
            || (record.mType == ESM::Armor::sRecordId
                && (record.mScript == ESM::RefId::stringRefId("LegionUniform")
                    || record.mScript == ESM::RefId::stringRefId("OrdinatorUniform")));
    }
    inline bool passiveScriptedItem(const ConstPtr& ptr)
    {
        return (ptr.getType() == ESM::Clothing::sRecordId
                && ptr.get<ESM::Clothing>()->mBase->mScript == ESM::RefId::stringRefId("CharGen_ring_keley"))
            || (ptr.getType() == ESM::Book::sRecordId
                && ptr.get<ESM::Book>()->mBase->mScript == ESM::RefId::stringRefId("CharGenStatsSheet"))
            || (ptr.getType() == ESM::Weapon::sRecordId
                && ptr.get<ESM::Weapon>()->mBase->mScript == ESM::RefId::stringRefId("CharGenDagger"))
            || (ptr.getType() == ESM::Armor::sRecordId
                && (ptr.get<ESM::Armor>()->mBase->mScript == ESM::RefId::stringRefId("LegionUniform")
                    || ptr.get<ESM::Armor>()->mBase->mScript == ESM::RefId::stringRefId("OrdinatorUniform")));
    }
    inline bool requiresQuestItemAcquisition(const InventoryItemRecord& record)
    {
        return record.mType == ESM::Clothing::sRecordId
            && record.mScript == ESM::RefId::stringRefId("CharGen_ring_keley");
    }
    inline bool passiveScriptedContainer(ESM::RefId script)
    {
        return script == ESM::RefId::stringRefId("CharGenFatigueBarrel")
            || script == ESM::RefId::stringRefId("treestumpScript");
    }
    inline bool passiveScriptedDoor(ESM::RefId script)
    {
        return script == ESM::RefId::stringRefId("CharGenDoorEnterCaptain")
            || script == ESM::RefId::stringRefId("CharGenDoorExitCaptain")
            || script == ESM::RefId::stringRefId("CharGenJournalMessage")
            || script == ESM::RefId::stringRefId("CharGenDoorExit")
            || script == ESM::RefId::stringRefId("CharGenCustomsDoor");
    }
    inline bool passiveScriptedNpc(ESM::RefId script)
    {
        return script == ESM::RefId::stringRefId("CharGenDialogueMessage")
            || script == ESM::RefId::stringRefId("CharGenClassNPC")
            || script == ESM::RefId::stringRefId("CharGenDoorGuardTalker")
            || script == ESM::RefId::stringRefId("CharGenDockGuard")
            || script == ESM::RefId::stringRefId("CharGenBoatGuard")
            || script == ESM::RefId::stringRefId("CharGenRaceNPC")
            || script == ESM::RefId::stringRefId("CharGenBoatNPC")
            || script == ESM::RefId::stringRefId("CharGenWalkNPC")
            || script == ESM::RefId::stringRefId("LocalState")
            || script == ESM::RefId::stringRefId("voduniusScript");
    }

    inline void validateEquipmentItemSlots(const InventoryItemRecord& record, ESM::RefNum identity, int64_t count,
        const std::array<ESM::RefNum, InventoryStore::Slots>& slots, bool npcStats)
    {
        bool found = false;
        for (int slot = 0; slot < InventoryStore::Slots; ++slot)
            if (identity == slots[slot])
            {
                if (found || !record.mSlots.contains(slot) || count == 0 || (!record.mSlots.mStack && std::abs(count) != 1)
                    || (!record.mStrikeOnly && !record.mConstant && !record.mWhenUsed && !record.mProjectileCastOnce && !record.mEnchant.empty()
                        && slot != InventoryStore::Slot_Shirt)
                    || (!record.mScript.empty()
                        && !((slot == InventoryStore::Slot_Shirt && npcStats)
                            || passiveScriptedItem(record)
                            || (scriptedRangedItem(record)
                                && (slot == InventoryStore::Slot_CarriedRight
                                    || slot == InventoryStore::Slot_Ammunition)))))
                    throw std::invalid_argument("Invalid equipment slot, count, duplicate item or unavailable effects");
                found = true;
            }
    }
}
#endif
