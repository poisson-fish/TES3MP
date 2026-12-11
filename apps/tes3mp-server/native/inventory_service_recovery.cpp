#include "inventory_service_internal.hpp"

namespace TES3MP::Native
{
    using namespace InventoryDetail;

    void InventoryService::recover(std::span<const std::byte> image, std::span<const ESM::RefId> references)
    {
        if (image.empty() || image.size() > MaximumNativeInventoryImageBytes)
            throw std::invalid_argument("Native inventory recovery image bound invalid");
        if (!isSparseWorldSave(image))
            throw std::invalid_argument("Native recovery requires TS3WLD01 sparse world save");
        recoverSparseWorld(image, references);
    }

    EquipmentBytes InventoryService::sealActor(std::span<const char> core, std::span<const char> actor,
        uint64_t tick, const std::array<float, 3>& velocity, const std::optional<MeleeAnimation>& melee,
        uint64_t target, bool contact, const std::optional<ActorCampaignCombat>& combat,
        const std::optional<ActorCampaignLife>& life,
        std::span<const ActorCampaignLife> neighborLives,
        std::span<const ActorCampaignProjectile> projectiles,
        std::span<const ActorCampaignTimedEffect> timedEffects,
        const std::optional<ActorCampaignCast>& casting, const DynamicActorSet* dynamicActors,
        const InventoryServiceBinding* characterBinding, std::span<const char> sharedScript,
        std::span<const char> personalScripts, std::span<const char> luaRuntime,
        const PersonalScripts::State* stagedPersonalState) const
    {
        if (!combat || !life)
            throw std::invalid_argument("Native sparse world seal requires combat and life state");
        return sealSparseFromActor(core, actor, tick, velocity, melee, target, contact, *combat, *life,
            neighborLives, projectiles, timedEffects, casting, dynamicActors, characterBinding,
            sharedScript, personalScripts, luaRuntime, stagedPersonalState);
    }

    EquipmentBytes InventoryService::stagedWeaponCore(std::span<const WeaponWear> wear,
        const PreparedNativeInventory* command, std::span<const ItemCharge> charges,
        const EquipmentRuntime::PreparedRespawn* respawn,
        std::span<const ProjectileRecovery> recoveries, EquipmentSessionValues* stagedValues,
        const EquipmentSessionValues* equipmentEffects, bool encodeCore) const
    {
        const size_t playersCount = playerCount();
        if (wear.size() > mRuntime.ownerCount() * MWWorld::InventoryStore::Slots
            || charges.size() > mRuntime.ownerCount() * PlainEquipmentValues::MaxItems || (wear.empty() && charges.empty() && recoveries.empty() && !stagedValues)
            || mWorld.getPtrRegistryRevision() >= std::numeric_limits<size_t>::max()
                - wear.size() - charges.size() - recoveries.size())
            throw std::invalid_argument("Native melee weapon wear candidate invalid");
        command = areaDoorCommand(command);
        const auto* transfer = dynamic_cast<const Transaction*>(command);
        const auto* equipment = dynamic_cast<const EquipmentTransaction*>(command);
        const auto* world = dynamic_cast<const WorldTransaction*>(command);
        const auto candidateValues = [&](size_t owner) {
            return equipmentEffects ? (owner < playersCount ? equipmentEffects->mActors[owner]
                    : equipmentEffects->mContainers.at(owner - playersCount))
                : respawn && respawn->owner() == owner ? respawn->values() : combatEquipmentValues(owner, command);
        };
        const uint64_t revision = transfer ? transfer->prepared.candidate().mRevision
            : equipment ? equipment->prepared.candidate().mRevision
            : world ? world->prepared.revision() : mWorld.getPtrRegistryRevision();
        if (revision >= std::numeric_limits<size_t>::max()
                - wear.size() - charges.size() - recoveries.size() - size_t(bool(respawn)) - size_t(equipmentEffects != nullptr))
            throw std::invalid_argument("Native melee inventory revision exhausted");
        std::vector<PlainEquipmentValues> actorValues;
        actorValues.reserve(playersCount);
        for (size_t i = 0; i < playersCount; ++i) actorValues.push_back(candidateValues(i));
        EquipmentSessionValues values{std::move(actorValues),
            revision + wear.size() + charges.size() + recoveries.size() + size_t(bool(respawn))
                + size_t(equipmentEffects != nullptr)};
        for (size_t i = playersCount; i < mRuntime.ownerCount(); ++i)
            values.mContainers.push_back(candidateValues(i));
        if (world)
        {
            values.mWorldItems = mRuntime.worldValues(&world->prepared);
            values.mWorldCells = mRuntime.preparedWorldCells(world->prepared);
        }
        for (size_t index = 0; index < wear.size(); ++index)
        {
            const auto& change = wear[index];
            if (change.owner >= mRuntime.ownerCount())
                throw std::invalid_argument("Native melee weapon wear owner invalid");
            if (respawn && change.owner == respawn->owner())
                throw std::invalid_argument("Respawning actor cannot wear a weapon in the same tick");
            const auto selected = equippedCandidateCondition(candidateValues(change.owner), change.slot, mRuntime.mStore);
            if (change.condition < 0
                || change.condition > change.before.mCondition
                || change.slot < 0 || change.slot >= MWWorld::InventoryStore::Slots
                || std::ranges::any_of(wear.first(index), [&](const auto& earlier) {
                    return earlier.owner == change.owner && earlier.slot == change.slot;
                })
                || !selected || selected->item != change.before
                || (change.remainder && (!std::isfinite(*change.remainder)
                    || *change.remainder <= -1.f || *change.remainder >= 1.f)))
                throw std::invalid_argument("Native melee weapon wear owner invalid");
            auto& owner = change.owner < playersCount ? values.mActors[change.owner] : values.mContainers.at(change.owner - playersCount);
            if (owner.mSlots[change.slot] != change.before.mItem)
                throw std::invalid_argument("Native melee weapon slot changed");
            const auto item = std::ranges::find(owner.mObjects, change.before.mItem,
                [](const auto& object) { return object.mRef.mRefNum; });
            if (item == owner.mObjects.end()) throw std::invalid_argument("Native melee weapon missing");
            item->mRef.mChargeInt = change.condition;
            if (change.remainder) item->mRef.mChargeIntRemainder = *change.remainder;
            if (change.condition == 0) owner.mSlots[change.slot] = {};
        }
        for (size_t index = 0; index < charges.size(); ++index)
        {
            const auto& charge = charges[index];
            if (std::ranges::any_of(charges.first(index), [&](const auto& earlier) {
                    return earlier.item == charge.item;
                })) throw std::invalid_argument("Duplicate native item charge source");
            if (charge.owner >= mRuntime.ownerCount()
                || (respawn && charge.owner == respawn->owner())
                || (!charge.consume && (!std::isfinite(charge.after) || charge.after < 0)))
                throw std::invalid_argument("Native item charge candidate invalid");
            auto& owner = charge.owner < playersCount ? values.mActors[charge.owner]
                : values.mContainers.at(charge.owner - playersCount);
            const auto item = std::ranges::find(owner.mObjects, charge.item,
                [](const auto& object) { return object.mRef.mRefNum; });
            if (item == owner.mObjects.end() || item->mRef.mEnchantmentCharge != charge.before)
                throw std::invalid_argument("Native item charge source changed");
            if (charge.consume)
            {
                if (item->mRef.mCount <= 0) throw std::invalid_argument("Native consumed item stack changed");
                --item->mRef.mCount;
                if (item->mRef.mCount == 0)
                    for (auto& slot : owner.mSlots) if (slot == charge.item) slot = {};
            }
            else item->mRef.mEnchantmentCharge = charge.after;
        }
        if (!recoveries.empty())
        {
            if (recoveries.size() > MaximumActorProjectiles)
                throw std::invalid_argument("Native projectile recovery capacity exceeded");
            auto counter = sessionLastGenerated(values, mWorld.getLastGeneratedRefNum());
            if (counter.mContentFile != -1 || recoveries.size() > UINT32_MAX - counter.mIndex)
                throw std::invalid_argument("Native projectile recovery identity exhausted");
            for (const auto& recovery : recoveries)
            {
                if (recovery.owner < playersCount || recovery.owner >= mRuntime.ownerCount())
                    throw std::invalid_argument("Native projectile recovery victim invalid");
                const auto* record = mRuntime.mStore.get<ESM::Weapon>().search(recovery.record);
                if (!record || (!record->mEnchant.empty()
                        && mRuntime.mStore.get<ESM::Enchantment>().find(record->mEnchant)->mData.mType
                            == ESM::Enchantment::WhenStrikes))
                    throw std::invalid_argument("Native projectile recovery source invalid");
                auto& recipient = values.mContainers.at(recovery.owner - playersCount);
                if (recipient.mObjects.size() >= PlainEquipmentValues::MaxItems)
                    throw std::invalid_argument("Native projectile recovery inventory full");
                ESM::ObjectState item;
                if (record->mScript.empty() && record->mEnchant.empty())
                {
                    item.blank();
                    item.mRef.mRefID = recovery.record;
                    item.mEnabled = 1;
                    item.mHasCustomState = false;
                }
                else
                {
                    if (recovery.sourceOwner >= mRuntime.ownerCount() || !recovery.source.isSet())
                        throw std::invalid_argument("Native scripted projectile source owner invalid");
                    const auto& source = recovery.sourceOwner < playersCount ? values.mActors[recovery.sourceOwner]
                        : values.mContainers.at(recovery.sourceOwner - playersCount);
                    const auto original = std::ranges::find(source.mObjects, recovery.source,
                        [](const auto& object) { return object.mRef.mRefNum; });
                    if (original == source.mObjects.end() || original->mRef.mRefID != recovery.record)
                        throw std::invalid_argument("Native scripted projectile source changed");
                    item = *original;
                }
                item.mRef.mRefNum = {++counter.mIndex, -1};
                item.mRef.mCount = 1;
                recipient.mObjects.push_back(std::move(item));
            }
            for (auto& actor : values.mActors) actor.mLastGenerated = counter;
            for (auto& recipient : values.mContainers) recipient.mLastGenerated = counter;
            if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
        }
        EquipmentBytes core;
        auto counter = sessionLastGenerated(values, mWorld.getLastGeneratedRefNum());
        for (const auto& value : values.mActors) counter.mIndex = std::max(counter.mIndex, value.mLastGenerated.mIndex);
        for (const auto& value : values.mContainers) counter.mIndex = std::max(counter.mIndex, value.mLastGenerated.mIndex);
        for (auto& value : values.mActors) value.mLastGenerated = counter;
        for (auto& value : values.mContainers) value.mLastGenerated = counter;
        if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
        if (stagedValues) *stagedValues = encodeCore ? values : std::move(values);
        if (encodeCore) mRuntime.encodeSession(std::move(values), core);
        return core;
    }
}
