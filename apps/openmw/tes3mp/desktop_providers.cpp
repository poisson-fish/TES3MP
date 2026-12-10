#include "../mwworld/regionalweather.hpp"
#include "desktop_providers.hpp"
#include "actor_presentation.hpp"
#include "../mwmechanics/deathanimation.hpp"
#include <apps/openmw/mwclass/creaturelevlist.hpp>
#include <components/esm3/loadlevlist.hpp>
#include "movement_mapping.hpp"
#include "engine_coordinator.hpp"
#include "../mwphysics/movementdata.hpp"
#include "../mwmechanics/movement.hpp"
#include "../mwclass/npcmovement.hpp"
#include <components/settings/values.hpp>

#include "../mwbase/dialoguemanager.hpp"
#include "../mwbase/environment.hpp"
#include "../mwbase/inputmanager.hpp"
#include "../mwbase/journal.hpp"
#include "../mwbase/luamanager.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/soundmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwgui/containeritemmodel.hpp"
#include "../mwgui/inventoryitemmodel.hpp"
#include "../mwgui/inventorywindow.hpp"
#include "../mwgui/itemmodel.hpp"
#include "../mwgui/worlditemmodel.hpp"
#include "../mwinput/actions.hpp"
#include "../mwmechanics/boundequipment.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/meleestate.hpp"
#include "../mwmechanics/npcstats.hpp"
#include "../mwmechanics/playerconstruction.hpp"
#include "../mwmechanics/security.hpp"
#include "../mwmechanics/spellcasting.hpp"
#include "../mwrender/animation.hpp"
#include "../mwrender/renderingmanager.hpp"
#include "../mwrender/replicatedactor.hpp"
#include "../mwrender/vismask.hpp"
#include "../mwsound/sound.hpp"
#include "../mwworld/actiontalk.hpp"
#include "../mwworld/cell.hpp"
#include "../mwworld/cellspaceid.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/containerstore.hpp"
#include "../mwworld/doormotion.hpp"
#include "../mwworld/inventoryitem.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/inventoryrecordid.hpp"
#include "../mwworld/inventorystore.hpp"
#include "../mwworld/manualref.hpp"
#include "../mwworld/placedrefid.hpp"
#include "../mwworld/player.hpp"
#include "../mwworld/ptr.hpp"
#include "../mwworld/scene.hpp"
#include "../mwworld/worldmodel.hpp"

#include <components/debug/debuglog.hpp>
#include <components/misc/constants.hpp>
#include <components/esm/position.hpp>
#include <components/esm/refid.hpp>
#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadbody.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadclas.hpp>
#include <components/esm3/loadbsgn.hpp>
#include <components/esm3/loadcont.hpp>
#include <components/esm3/loaddoor.hpp>
#include <components/esm3/loadregn.hpp>
#include <components/esm3/loadskil.hpp>
#include <components/esm3/loadench.hpp>
#include <components/esm3/loadgmst.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadspel.hpp>
#include <components/esm3/loadstat.hpp>
#include <components/esm3/loadweap.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <tes3mp/fixed_tick_scheduler.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <ranges>
#include <set>
#include <tuple>
#include <utility>

namespace TES3MP::OpenMWAdapter
{
    namespace
    {
        const ESM::EffectList* magicVisualEffects(const MWWorld::ESMStore& store,
            uint8_t sourceKind, const std::string& record)
        {
            const auto id = ESM::RefId::stringRefId(record);
            if (sourceKind == uint8_t(MagicUseSourceKind::Spell))
            {
                const auto* spell = store.get<ESM::Spell>().search(id);
                return spell ? &spell->mEffects : nullptr;
            }
            const auto* enchantment = store.get<ESM::Enchantment>().search(id);
            return enchantment ? &enchantment->mEffects : nullptr;
        }

        struct MagicBoltVisual
        {
            std::vector<VFS::Path::Normalized> models;
            std::string particle;
            std::array<float, 4> lightColor{};
            std::set<ESM::RefId> sounds;
        };

        std::optional<MagicBoltVisual> magicBoltVisual(
            const MWWorld::ESMStore& store, uint8_t sourceKind, const std::string& record)
        {
            const auto* effects = magicVisualEffects(store, sourceKind, record);
            if (!effects) return {};
            MagicBoltVisual result;
            std::vector<ESM::RefId> ids;
            for (const auto& effect : effects->mList)
                if (effect.mData.mRange == ESM::RT_Target)
                {
                    const auto* visual = store.get<ESM::MagicEffect>().search(effect.mData.mEffectID);
                    if (!visual) return {};
                    ids.push_back(visual->mBolt.empty()
                        ? ESM::RefId::stringRefId("VFX_DefaultBolt") : visual->mBolt);
                    if (ids.size() == 1) result.particle = visual->mParticle;
                    const auto color = visual->getColor();
                    for (size_t i = 0; i < result.lightColor.size(); ++i)
                        result.lightColor[i] += color[int(i)];
                    const auto sound = visual->mBoltSound.empty()
                        ? store.get<ESM::Skill>().find(visual->mData.mSchool)->mSchool->mBoltSound
                        : visual->mBoltSound;
                    if (!sound.empty()) result.sounds.insert(sound);
                }
            if (ids.empty()) return {};
            for (auto& channel : result.lightColor) channel /= float(ids.size());
            if (ids.size() > 1)
            {
                const std::size_t multiIndex = std::min<std::size_t>(ids.size(), 9);
                const auto multiId = ESM::RefId::stringRefId("VFX_Multiple" + std::to_string(multiIndex));
                if (store.get<ESM::Static>().search(multiId))
                    ids.insert(ids.begin(), multiId);
                result.particle.clear();
            }
            const auto fallbackId = ESM::RefId::stringRefId("VFX_DefaultBolt");
            for (const auto& id : ids)
            {
                const auto resolvedId = store.get<ESM::Static>().search(id) ? id
                    : (store.get<ESM::Static>().search(fallbackId) ? fallbackId : ESM::RefId{});
                if (resolvedId.empty()) continue;
                MWWorld::ManualRef ref(store, resolvedId);
                const auto ptr = ref.getPtr();
                result.models.push_back(ptr.getClass().getCorrectedModel(ptr));
            }
            return result;
        }

        std::string continuousVisualId(std::uint16_t effect)
        {
            return "tes3mp-active-magic/" + std::to_string(effect);
        }

        bool presentMagicImpact(MWBase::World& world, const MagicImpactCue& cue, const MWWorld::Ptr& target)
        {
            const auto& store = world.getStore();
            const auto* effects = magicVisualEffects(store, cue.sourceKind, cue.record);
            if (!effects) return false;
            if (cue.presentation == 2)
            {
                if (!target.isEmpty()) MWMechanics::playSpellFailure(target, ESM::MagicSchool::indexToSkillRefId(cue.school));
                return true;
            }
            if (cue.range == 3)
            {
                if (target.isEmpty()) return true;
                MWMechanics::CastSpell cast(target, {});
                if (cue.sourceKind == 0) cast.playSpellCastingEffects(store.get<ESM::Spell>().find(ESM::RefId::stringRefId(cue.record)));
                else cast.playSpellCastingEffects(store.get<ESM::Enchantment>().find(ESM::RefId::stringRefId(cue.record)));
                cast.playSpellCastingHands(effects->mList);
                return true;
            }
            if (cue.presentation == 1)
            {
                if (cue.ordinal >= effects->mList.size()) return false;
                if (target.isEmpty() || cue.outcome == 1 || cue.outcome == 4) return true;
                if (cue.outcome == 2 || cue.outcome == 3)
                    MWMechanics::playSpellProtection(target, cue.outcome == 2);
                else
                {
                    const auto* visual = store.get<ESM::MagicEffect>().find(effects->mList[cue.ordinal].mData.mEffectID);
                    // Committed snapshots own continuous loops and their cleanup.
                    MWMechanics::playEffects(target, *visual, true, false);
                    if (cue.targetKind >= 3 && (visual->mId == ESM::MagicEffect::Lock || visual->mId == ESM::MagicEffect::Open))
                    {
                        MWMechanics::playSpellObjectGlow(target, *visual);
                        if (cue.objectSound) MWMechanics::playSpellObjectSound(target, cue.objectSound == 1);
                    }
                }
                return true;
            }
            const osg::Vec3f point(cue.position[0], cue.position[1], cue.position[2]);
            for (const auto& effect : effects->mList)
                if (effect.mData.mRange == cue.range)
                    MWMechanics::playSpellExplosion(effect.mData, point, cue.actorHit, cue.fromProjectile);
            return true;
        }

        void setParalyzed(MWMechanics::CreatureStats& stats, bool paralyzed)
        {
            auto& effects = stats.getMagicEffects();
            effects.add(MWMechanics::EffectKey(ESM::MagicEffect::Paralyze),
                MWMechanics::EffectParam((paralyzed ? 1.f : 0.f)
                    - effects.getOrDefault(ESM::MagicEffect::Paralyze).getMagnitude()));
        }
        constexpr double PositionScale = 1024.0;

        std::int64_t roundTiesToEven(double value) noexcept
        {
            const double lower = std::floor(value);
            const double fraction = value - lower;
            if (fraction < 0.5)
                return static_cast<std::int64_t>(lower);
            if (fraction > 0.5)
                return static_cast<std::int64_t>(lower + 1.0);
            const auto lowerInteger = static_cast<std::int64_t>(lower);
            return lowerInteger % 2 == 0 ? lowerInteger : lowerInteger + 1;
        }

        Turn32 turnFromOpenMW(float rad) noexcept
        {
            return networkTurnFromOpenMW(rad);
        }

        ESM::RefId refId(std::string_view value)
        {
            return ESM::RefId::stringRefId(value);
        }

        const DesktopCellSpaceMapping* mappingFor(
            const DesktopContentMapping& mapping, CellSpaceId id, CellSpaceKind kind)
        {
            const auto found = std::ranges::find_if(
                mapping.cellSpaces, [&](const auto& value) { return value.id == id && value.kind == kind; });
            return found == mapping.cellSpaces.end() ? nullptr : &*found;
        }

        const MWWorld::InteriorCellSpaceMap& cachedInteriorCellSpaces(const MWWorld::ESMStore& store)
        {
            static const MWWorld::ESMStore* sStore = nullptr;
            static MWWorld::InteriorCellSpaceMap sSpaces;
            if (sStore != &store)
            {
                sSpaces = MWWorld::interiorCellSpaces(store);
                sStore = &store;
            }
            return sSpaces;
        }

        std::optional<CellId> toCanonical(const MWWorld::Cell& cell, const DesktopContentMapping& mapping)
        {
            if (mapping.manifest.openWorld())
            {
                if (!cell.isExterior())
                {
                    if (!cell.getId().is<ESM::StringRefId>() || cell.getId().empty())
                        return std::nullopt;
                    const auto id = CellSpaceId::fromValue(MWWorld::interiorCellSpaceId(cell.getId()));
                    return id ? std::optional<CellId>(CellId::interior(*id)) : std::nullopt;
                }
                if (cell.getWorldSpace() != ESM::Cell::sDefaultWorldspaceId)
                    return std::nullopt;
                const auto worldspace = CellSpaceId::fromValue(MWWorld::DefaultExteriorCellSpaceId);
                return worldspace ? std::optional<CellId>(CellId::exterior(*worldspace, cell.getGridX(), cell.getGridY()))
                                  : std::nullopt;
            }
            // Local input may briefly enter a known cell space outside the server's exact-cell catalog while
            // OpenMW finishes new-game startup. Preserve that request for authoritative server rejection and
            // correction; only genuinely unmapped local records are content-mapping failures.
            if (!cell.isExterior())
            {
                const auto found = std::ranges::find_if(mapping.cellSpaces, [&](const auto& value) {
                    return value.kind == CellSpaceKind::Interior && cell.getId() == refId(value.record);
                });
                if (found == mapping.cellSpaces.end())
                    return std::nullopt;
                return CellId::interior(found->id);
            }
            const auto found = std::ranges::find_if(mapping.cellSpaces, [&](const auto& value) {
                return value.kind == CellSpaceKind::Exterior && cell.getWorldSpace() == refId(value.record);
            });
            if (found == mapping.cellSpaces.end())
                return std::nullopt;
            return CellId::exterior(found->id, cell.getGridX(), cell.getGridY());
        }

        ESM::Position toOpenMW(const Transform& transform)
        {
            ESM::Position result{};
            const auto position = transform.position();
            result.pos[0] = static_cast<float>(static_cast<double>(position.x()) / PositionScale);
            result.pos[1] = static_cast<float>(static_cast<double>(position.y()) / PositionScale);
            result.pos[2] = static_cast<float>(static_cast<double>(position.z()) / PositionScale);
            const auto orientation = transform.orientation();
            const auto radians = [](Turn32 turn) {
                return static_cast<float>(openMWRadiansFromNetwork(turn));
            };
            result.rot[0] = radians(orientation.x());
            result.rot[1] = radians(orientation.y());
            result.rot[2] = radians(orientation.z());
            return result;
        }

        ESM::Position toOpenMW(const RemoteMotionPose& pose)
        {
            ESM::Position result{};
            result.pos[0] = static_cast<float>(pose.x / PositionScale);
            result.pos[1] = static_cast<float>(pose.y / PositionScale);
            result.pos[2] = static_cast<float>(pose.z / PositionScale);
            const auto radians = [](Turn32 turn) {
                return static_cast<float>(openMWRadiansFromNetwork(turn));
            };
            result.rot[0] = radians(pose.orientation.x());
            result.rot[1] = radians(pose.orientation.y());
            result.rot[2] = radians(pose.orientation.z());
            return result;
        }

        MWWorld::CellStore* resolveCell(const CellId& cell, const DesktopContentMapping& mapping)
        {
            if (!mapping.manifest.contains(cell))
                return nullptr;
            auto worldModel = MWBase::Environment::get().getWorldModel();
            if (!worldModel)
                return nullptr;
            if (mapping.manifest.openWorld())
            {
                if (const auto* interior = cell.asInterior())
                {
                    const auto store = MWBase::Environment::get().getESMStore();
                    const auto& interiors = cachedInteriorCellSpaces(*store);
                    const auto found = interiors.find(interior->cellSpace().value());
                    return found != interiors.end() ? worldModel->findCell(found->second) : nullptr;
                }
                const auto* exterior = cell.asExterior();
                if (!exterior || exterior->worldspace().value() != MWWorld::DefaultExteriorCellSpaceId)
                    return nullptr;
                return &worldModel->getExterior(
                    ESM::ExteriorCellLocation(exterior->gridX(), exterior->gridY(), ESM::Cell::sDefaultWorldspaceId));
            }
            if (const auto* interior = cell.asInterior())
            {
                const auto* local = mappingFor(mapping, interior->cellSpace(), CellSpaceKind::Interior);
                return local ? worldModel->findCell(refId(local->record)) : nullptr;
            }
            const auto* exterior = cell.asExterior();
            const auto* local
                = exterior ? mappingFor(mapping, exterior->worldspace(), CellSpaceKind::Exterior) : nullptr;
            if (!local)
                return nullptr;
            return &worldModel->getExterior(
                ESM::ExteriorCellLocation(exterior->gridX(), exterior->gridY(), refId(local->record)));
        }

        ProviderResult mapReplicatedActorResult(MWRender::ReplicatedActorResult result)
        {
            using Result = MWRender::ReplicatedActorResult;
            switch (result)
            {
                case Result::Accepted:
                case Result::AnimationFallback:
                    return ProviderResult::Accepted;
                case Result::InvalidAppearanceRecord:
                case Result::MissingAppearanceDependency:
                    return ProviderResult::ContentMappingFailed;
                case Result::ResourceLoadFailed:
                case Result::CapacityExceeded:
                case Result::InvalidPose:
                case Result::LifecycleViolation:
                    return ProviderResult::PresentationFailed;
            }
            return ProviderResult::PresentationFailed;
        }

        const char* replicatedActorResultName(MWRender::ReplicatedActorResult result) noexcept
        {
            using Result = MWRender::ReplicatedActorResult;
            switch (result)
            {
                case Result::Accepted:
                    return "accepted";
                case Result::InvalidAppearanceRecord:
                    return "invalid_appearance_record";
                case Result::MissingAppearanceDependency:
                    return "missing_appearance_dependency";
                case Result::ResourceLoadFailed:
                    return "resource_load_failed";
                case Result::CapacityExceeded:
                    return "capacity_exceeded";
                case Result::InvalidPose:
                    return "invalid_pose";
                case Result::LifecycleViolation:
                    return "lifecycle_violation";
                case Result::AnimationFallback:
                    return "animation_fallback";
            }
            return "unknown";
        }

        MWRender::ReplicatedActorLocomotion toOpenMW(RemoteLocomotionAnimation animation) noexcept
        {
            using Source = RemoteLocomotionAnimation;
            using Target = MWRender::ReplicatedActorLocomotion;
            switch (animation)
            {
                case Source::Idle:
                    return Target::Idle;
                case Source::SneakIdle:
                    return Target::SneakIdle;
                case Source::WalkForward:
                    return Target::WalkForward;
                case Source::WalkBack:
                    return Target::WalkBack;
                case Source::WalkLeft:
                    return Target::WalkLeft;
                case Source::WalkRight:
                    return Target::WalkRight;
                case Source::RunForward:
                    return Target::RunForward;
                case Source::RunBack:
                    return Target::RunBack;
                case Source::RunLeft:
                    return Target::RunLeft;
                case Source::RunRight:
                    return Target::RunRight;
                case Source::SneakForward:
                    return Target::SneakForward;
                case Source::SneakBack:
                    return Target::SneakBack;
                case Source::SneakLeft:
                    return Target::SneakLeft;
                case Source::SneakRight:
                    return Target::SneakRight;
                case Source::Jump:
                    return Target::Jump;
            }
            return Target::Idle;
        }

        bool sameReplicatedState(const SpatialEntitySnapshot& left, const SpatialEntitySnapshot& right) noexcept
        {
            return left.playerId() == right.playerId() && left.entityId() == right.entityId()
                && left.entityRevision() == right.entityRevision() && left.authorityEpoch() == right.authorityEpoch()
                && left.transform() == right.transform() && left.linearVelocity() == right.linearVelocity()
                && left.locomotionMode() == right.locomotionMode();
        }

        bool sameReplicatedState(const ActorSpatialSnapshot& left, const ActorSpatialSnapshot& right) noexcept
        {
            return left.actorId() == right.actorId() && left.entityId() == right.entityId()
                && left.prototypeId() == right.prototypeId() && left.entityRevision() == right.entityRevision()
                && left.authorityEpoch() == right.authorityEpoch() && left.transform() == right.transform()
                && left.linearVelocity() == right.linearVelocity() && left.activity() == right.activity();
        }
    }

    std::optional<DesktopContentMapping> DesktopContentMapping::create(ContentManifest manifest,
        std::span<const DesktopCellSpaceMapping> cellSpaces, AppearanceId appearanceId, std::string avatarNpc,
        std::span<const DesktopActorPrototypeMapping> actorPrototypes,
        std::span<const DesktopInteractiveObjectMapping> interactiveObjects,
        std::span<const DesktopItemPrototypeMapping> itemPrototypes,
        std::span<const DesktopContainerMapping> containers, std::span<const DesktopQuestMapping> quests,
        std::span<const DesktopDialogueChoiceMapping> dialogueChoices,
        std::span<const DesktopWeatherRegionMapping> weatherRegions, std::span<const DesktopWeatherMapping> weather,
        std::span<const DesktopSpellMapping> spells)
    try
    {
        if (appearanceId != manifest.defaultAppearance() || avatarNpc.empty()
            || (!manifest.openWorld() && cellSpaces.size() != manifest.cellSpaces().size())
            || (manifest.openWorld() && !cellSpaces.empty()))
            return std::nullopt;
        std::vector<DesktopCellSpaceMapping> mappings(cellSpaces.begin(), cellSpaces.end());
        std::ranges::sort(mappings, {}, &DesktopCellSpaceMapping::id);
        for (std::size_t index = 0; index < mappings.size(); ++index)
        {
            const auto& mapping = mappings[index];
            const auto declaration
                = std::ranges::lower_bound(manifest.cellSpaces(), mapping.id, {}, &CellSpaceDeclaration::id);
            if (mapping.record.empty() || declaration == manifest.cellSpaces().end() || declaration->id != mapping.id
                || declaration->kind != mapping.kind || (index != 0 && mappings[index - 1].id == mapping.id))
                return std::nullopt;
            const auto local = refId(mapping.record);
            if (local == refId(avatarNpc))
                return std::nullopt;
            for (std::size_t prior = 0; prior < index; ++prior)
                if (local == refId(mappings[prior].record))
                    return std::nullopt;
        }
        std::vector<DesktopActorPrototypeMapping> prototypes(actorPrototypes.begin(), actorPrototypes.end());
        std::ranges::sort(prototypes, {}, &DesktopActorPrototypeMapping::id);
        for (std::size_t index = 0; index < prototypes.size(); ++index)
        {
            if (prototypes[index].record.empty() || (index != 0 && prototypes[index - 1].id == prototypes[index].id))
                return std::nullopt;
            const auto local = refId(prototypes[index].record);
            if (local == refId(avatarNpc))
                return std::nullopt;
            for (const auto& mapping : mappings)
                if (local == refId(mapping.record))
                    return std::nullopt;
            for (std::size_t prior = 0; prior < index; ++prior)
                if (local == refId(prototypes[prior].record))
                    return std::nullopt;
        }
        std::vector<DesktopInteractiveObjectMapping> objects(interactiveObjects.begin(), interactiveObjects.end());
        std::ranges::sort(objects, {}, &DesktopInteractiveObjectMapping::id);
        std::vector<std::pair<std::uint32_t, std::int32_t>> objectRefs;
        objectRefs.reserve(objects.size());
        for (std::size_t index = 0; index < objects.size(); ++index)
        {
            if (objects[index].refNumContentFile < -1 || (index != 0 && objects[index - 1].id == objects[index].id))
                return std::nullopt;
            objectRefs.emplace_back(objects[index].refNumIndex, objects[index].refNumContentFile);
        }
        std::ranges::sort(objectRefs);
        for (std::size_t index = 1; index < objectRefs.size(); ++index)
        {
            if (objectRefs[index - 1].first == objectRefs[index].first
                && (objectRefs[index - 1].second == -1 || objectRefs[index].second == -1
                    || objectRefs[index - 1].second == objectRefs[index].second))
                return std::nullopt;
        }
        std::vector<DesktopItemPrototypeMapping> items(itemPrototypes.begin(), itemPrototypes.end());
        std::ranges::sort(items, {}, &DesktopItemPrototypeMapping::id);
        for (std::size_t index = 0; index < items.size(); ++index)
        {
            if (items[index].record.empty() || (index != 0 && items[index - 1].id == items[index].id))
                return std::nullopt;
            for (std::size_t prior = 0; prior < index; ++prior)
                if (refId(items[prior].record) == refId(items[index].record))
                    return std::nullopt;
        }
        std::vector<DesktopContainerMapping> containerMappings(containers.begin(), containers.end());
        std::ranges::sort(containerMappings, {}, &DesktopContainerMapping::id);
        std::vector<std::pair<std::uint32_t, std::int32_t>> containerRefs;
        for (std::size_t index = 0; index < containerMappings.size(); ++index)
        {
            if (containerMappings[index].refNumContentFile < -1
                || (index != 0 && containerMappings[index - 1].id == containerMappings[index].id))
                return std::nullopt;
            containerRefs.emplace_back(
                containerMappings[index].refNumIndex, containerMappings[index].refNumContentFile);
        }
        std::ranges::sort(containerRefs);
        for (std::size_t index = 1; index < containerRefs.size(); ++index)
            if (containerRefs[index - 1].first == containerRefs[index].first
                && (containerRefs[index - 1].second == -1 || containerRefs[index].second == -1
                    || containerRefs[index - 1].second == containerRefs[index].second))
                return std::nullopt;
        std::vector<DesktopQuestMapping> questMappings(quests.begin(), quests.end());
        std::ranges::sort(questMappings, {}, &DesktopQuestMapping::id);
        for (std::size_t index = 0; index < questMappings.size(); ++index)
        {
            if (questMappings[index].record.empty()
                || (index != 0 && questMappings[index - 1].id == questMappings[index].id))
                return std::nullopt;
            for (std::size_t prior = 0; prior < index; ++prior)
                if (refId(questMappings[prior].record) == refId(questMappings[index].record))
                    return std::nullopt;
        }
        std::vector<DesktopDialogueChoiceMapping> choiceMappings(dialogueChoices.begin(), dialogueChoices.end());
        std::ranges::sort(choiceMappings, {}, &DesktopDialogueChoiceMapping::id);
        for (std::size_t index = 0; index < choiceMappings.size(); ++index)
        {
            if (index != 0 && choiceMappings[index - 1].id == choiceMappings[index].id)
                return std::nullopt;
            for (std::size_t prior = 0; prior < index; ++prior)
                if (choiceMappings[prior].localChoice == choiceMappings[index].localChoice)
                    return std::nullopt;
        }
        std::vector<DesktopWeatherRegionMapping> regionMappings(weatherRegions.begin(), weatherRegions.end());
        std::ranges::sort(regionMappings, {}, &DesktopWeatherRegionMapping::id);
        for (std::size_t index = 0; index < regionMappings.size(); ++index)
        {
            if (regionMappings[index].record.empty()
                || (index != 0 && regionMappings[index - 1].id == regionMappings[index].id))
                return std::nullopt;
            for (std::size_t prior = 0; prior < index; ++prior)
                if (refId(regionMappings[prior].record) == refId(regionMappings[index].record))
                    return std::nullopt;
        }
        std::vector<DesktopWeatherMapping> weatherMappings(weather.begin(), weather.end());
        std::ranges::sort(weatherMappings, {}, &DesktopWeatherMapping::id);
        for (std::size_t index = 0; index < weatherMappings.size(); ++index)
        {
            if (weatherMappings[index].record.empty()
                || (index != 0 && weatherMappings[index - 1].id == weatherMappings[index].id))
                return std::nullopt;
            for (std::size_t prior = 0; prior < index; ++prior)
                if (refId(weatherMappings[prior].record) == refId(weatherMappings[index].record))
                    return std::nullopt;
        }
        std::vector<DesktopSpellMapping> spellMappings(spells.begin(), spells.end());
        std::ranges::sort(spellMappings, {}, &DesktopSpellMapping::id);
        for (std::size_t index = 0; index < spellMappings.size(); ++index)
        {
            if (spellMappings[index].record.empty()
                || (index != 0 && spellMappings[index - 1].id == spellMappings[index].id))
                return std::nullopt;
            for (std::size_t prior = 0; prior < index; ++prior)
                if (refId(spellMappings[prior].record) == refId(spellMappings[index].record))
                    return std::nullopt;
        }
        return DesktopContentMapping{ std::move(manifest), std::move(mappings), appearanceId, std::move(avatarNpc),
            std::move(prototypes), std::move(objects), std::move(items), std::move(containerMappings),
            std::move(questMappings), std::move(choiceMappings), std::move(regionMappings), std::move(weatherMappings),
            std::move(spellMappings) };
    }
    catch (...)
    {
        return std::nullopt;
    }

    class DesktopSemanticInput::Impl
    {
    public:
        std::optional<DesktopContentMapping> mapping;
        const PresentationProvider* presentation = nullptr;
        std::optional<ObjectInteractionCapture> pendingInteraction;
        std::optional<InventoryTransactionCapture> pendingInventoryTransaction;
        std::optional<MeleeAttackCapture> pendingMeleeAttack;
        std::optional<MagicUseCapture> pendingMagicUse;
        bool interceptorInstalled = false;
        std::optional<osg::Vec3f> lastPosition;
        std::optional<std::chrono::steady_clock::time_point> lastSampleTime;
        LinearVelocity3 lastVelocity{ 0, 0, 0 };

        void ensureInterceptor(DesktopSemanticInput* self)
        {
            if (interceptorInstalled)
                return;
            try
            {
                auto world = MWBase::Environment::get().getWorld();
                if (!world)
                    return;
                MWWorld::Player& player = world->getPlayer();
                player.setActivationInterceptor([self](const MWWorld::Ptr& toActivate, const MWWorld::Ptr& actor) {
                    return self->handleActivation(toActivate, actor);
                });
                player.setMeleeTargetProvider([self](std::vector<MWWorld::Ptr>& targets) {
                    auto* presentation = dynamic_cast<const DesktopPresentation*>(self->mImpl->presentation);
                    if (presentation)
                        presentation->appendMeleeTargets(targets);
                });
                player.setMeleeHitInterceptor([self](float strength, int type, const MWWorld::Ptr& victim) {
                    auto* presentation = dynamic_cast<const DesktopPresentation*>(self->mImpl->presentation);
                    if (!presentation)
                        return false;
                    auto capture = presentation->captureMeleeAttack(victim, strength, type);
                    if (!capture && !victim.isEmpty())
                        capture = presentation->captureMeleeAttack({}, strength, type);
                    if (capture && !self->mImpl->pendingMeleeAttack)
                        self->mImpl->pendingMeleeAttack = std::move(*capture);
                    // An unmapped/rejected contact must not mutate local gameplay.
                    return true;
                });
                player.setRangedReleaseInterceptor([self](float strength) {
                    auto* presentation = dynamic_cast<const DesktopPresentation*>(self->mImpl->presentation);
                    if (presentation && !self->mImpl->pendingMeleeAttack)
                        self->mImpl->pendingMeleeAttack = presentation->captureRangedAttack(strength);
                    // The server owns the release, ammo cost and impact. A missed
                    // or unmapped aim must never fall through to local gameplay.
                    return true;
                });
                player.setMagicCastInterceptor([self](bool release, const ESM::RefId& spell, const MWWorld::Ptr& item,
                                                   const MWWorld::Ptr& target) {
                    auto* presentation = dynamic_cast<const DesktopPresentation*>(self->mImpl->presentation);
                    if (!presentation)
                        return false;
                    const bool supported = presentation->captureMagicUse(spell, item, {}).has_value();
                    if (supported && !release)
                    {
                        const bool isMagicItem = spell.empty() && !item.isEmpty();
                        if (!isMagicItem || Settings::game().mUseMagicItemAnimations)
                            presentation->predictMagicCast(spell.empty() ? item.getClass().getEnchantment(item) : spell);
                    }
                    if (supported && release)
                    {
                        auto capture = presentation->captureMagicUse(spell, item, target);
                        if (capture && !self->mImpl->pendingMagicUse)
                            self->mImpl->pendingMagicUse = std::move(*capture);
                    }
                    return true;
                });
                MWGui::ItemModel::setTransferInterceptor([self](MWGui::ItemModel& source, const MWGui::ItemStack& item,
                                                             std::size_t count, MWGui::ItemModel& target) {
                    auto* presentation = dynamic_cast<const DesktopPresentation*>(self->mImpl->presentation);
                    if (!presentation)
                        return false;
                    auto capture = presentation->inventoryTransfer(source, item.mBase, count, target);
                    if (capture && !self->mImpl->pendingInventoryTransaction)
                        self->mImpl->pendingInventoryTransaction = std::move(*capture);
                    return capture.has_value() || presentation->observesInventoryItem(item.mBase);
                });
                MWGui::ItemModel::setTakeAllInterceptor([self](MWGui::ItemModel& source, MWGui::ItemModel& target) {
                    auto* presentation = dynamic_cast<const DesktopPresentation*>(self->mImpl->presentation);
                    if (!presentation || self->mImpl->pendingInventoryTransaction || source.getItemCount() == 0)
                        return;
                    // One observed source stack witnesses the owner. The server
                    // enumerates the entire inventory at this revision.
                    auto capture = presentation->inventoryTransfer(source, source.getItem(0).mBase, 1, target);
                    if (capture && capture->kind == InventoryTransactionKind::TakeFromContainer)
                    {
                        capture->kind = InventoryTransactionKind::TakeAllFromContainer;
                        self->mImpl->pendingInventoryTransaction = std::move(*capture);
                    }
                });
                MWGui::InventoryWindow::setPickupItemInterceptor([self](const MWWorld::Ptr& item) {
                    return self->handleActivation(item, MWWorld::Ptr{});
                });
                MWGui::InventoryWindow::setUseItemInterceptor([self](const MWWorld::Ptr& item) {
                    auto* presentation = dynamic_cast<const DesktopPresentation*>(self->mImpl->presentation);
                    if (!presentation)
                        return false;
                    auto capture = presentation->inventoryUse(item);
                    if (capture && !self->mImpl->pendingInventoryTransaction)
                        self->mImpl->pendingInventoryTransaction = std::move(*capture);
                    return capture.has_value() || presentation->observesInventoryItem(item);
                });
                MWMechanics::Security::setAttemptInterceptor(
                    [self](const MWWorld::Ptr& target, const MWWorld::Ptr& tool, bool disarm) {
                        auto* presentation = dynamic_cast<const DesktopPresentation*>(self->mImpl->presentation);
                        if (!presentation)
                            return false;
                        auto capture = presentation->captureSecurityAttempt(target, tool, disarm);
                        if (capture && !self->mImpl->pendingInteraction)
                            self->mImpl->pendingInteraction = std::move(*capture);
                        return true;
                    });
                interceptorInstalled = true;
            }
            catch (...)
            {
            }
        }

        void clearInterceptor()
        {
            if (!interceptorInstalled)
                return;
            try
            {
                auto world = MWBase::Environment::get().getWorld();
                if (world)
                {
                    world->getPlayer().clearActivationInterceptor();
                    world->getPlayer().clearMeleeCombatInterceptors();
                    world->getPlayer().clearMagicCastInterceptor();
                }
                MWGui::ItemModel::clearTransferInterceptor();
                MWGui::InventoryWindow::clearUseItemInterceptor();
                MWGui::InventoryWindow::clearPickupItemInterceptor();
                MWMechanics::Security::clearAttemptInterceptor();
            }
            catch (...)
            {
            }
            interceptorInstalled = false;
        }
    };

    DesktopSemanticInput::DesktopSemanticInput()
        : mImpl(std::make_unique<Impl>())
    {
    }

    DesktopSemanticInput::~DesktopSemanticInput() = default;

    void DesktopSemanticInput::configure(DesktopContentMapping mapping, const PresentationProvider* presentation)
    {
        mImpl->mapping = std::move(mapping);
        mImpl->presentation = presentation;
    }

    void DesktopSemanticInput::clearSessionState() noexcept
    {
        mImpl->clearInterceptor();
        mImpl->pendingInteraction.reset();
        mImpl->pendingInventoryTransaction.reset();
        mImpl->pendingMeleeAttack.reset();
        mImpl->pendingMagicUse.reset();
        mImpl->lastPosition.reset();
        mImpl->lastSampleTime.reset();
        mImpl->lastVelocity = LinearVelocity3(0, 0, 0);
    }

    bool DesktopSemanticInput::handleActivation(const MWWorld::Ptr& toActivate, const MWWorld::Ptr& player) noexcept
    {
        try
        {
            (void)player;
            if (toActivate.isEmpty() || !mImpl->mapping)
                return false;

            if (toActivate.getType() == ESM::Door::sRecordId)
            {
                // Unsupported native doors must never fall through to local
                // teleport, unlocking or trap execution.
                queueObjectActivation(toActivate);
                return true;
            }
            auto* presentation = dynamic_cast<const DesktopPresentation*>(mImpl->presentation);
            if (toActivate.getType() == ESM::Container::sRecordId)
            {
                if (queueObjectActivation(toActivate))
                    return true;
                return !presentation || !presentation->observesInventoryContainer(toActivate);
            }
            if (presentation && presentation->activateReplicatedNpc(toActivate, player))
                return true;
            auto capture = presentation ? presentation->inventoryPickup(toActivate) : std::nullopt;
            if (!capture)
                return MWWorld::ContainerStore::isStorableType(toActivate.getType());
            if (!mImpl->pendingInventoryTransaction)
                mImpl->pendingInventoryTransaction = std::move(*capture);
            return true;
        }
        catch (...)
        {
            return !toActivate.isEmpty() && (toActivate.getType() == ESM::Door::sRecordId
                || toActivate.getType() == ESM::Container::sRecordId
                || MWWorld::ContainerStore::isStorableType(toActivate.getType()));
        }
    }

    bool DesktopSemanticInput::queueObjectActivation(const MWWorld::Ptr& object) noexcept
    {
        try
        {
            if (object.isEmpty() || !mImpl->mapping)
                return false;
            const bool scriptedCorpse = object.getType() == ESM::NPC::sRecordId
                && object.getClass().getCreatureStats(object).isDead()
                && !object.getClass().getScript(object).empty();
            const bool scriptedContainer = scriptedCorpse
                || (object.getType() == ESM::Container::sRecordId
                    && !object.getClass().getScript(object).empty());
            if (object.getType() != ESM::Door::sRecordId && !scriptedContainer)
                return false;

            const auto refNum = object.getCellRef().getRefNum();
            std::optional<InteractiveObjectId> objectId;
            bool explicitlyMapped = false;
            const auto placed = MWWorld::placedRefId(refNum, MWBase::Environment::get().getWorld()->getContentFiles());
            if (!scriptedContainer && placed && mImpl->presentation
                && mImpl->presentation->observedObjectRevision(*InteractiveObjectId::fromValue(*placed)))
            {
                objectId = InteractiveObjectId::fromValue(*placed);
                explicitlyMapped = true;
            }
            if (!objectId && scriptedContainer && placed && mImpl->mapping->manifest.openWorld())
            {
                objectId = InteractiveObjectId::fromValue(*placed);
                explicitlyMapped = true;
            }
            for (const auto& objMap : mImpl->mapping->interactiveObjects)
            {
                if (objectId) break;
                if (objMap.refNumIndex == refNum.mIndex
                    && (!scriptedContainer || objMap.id.value() == placed)
                    && (objMap.refNumContentFile == -1 || objMap.refNumContentFile == refNum.mContentFile))
                {
                    objectId = objMap.id;
                    explicitlyMapped = true;
                    break;
                }
            }
            if (scriptedContainer && !objectId)
                return false;
            if (!objectId)
            {
                objectId = InteractiveObjectId::fromValue(refNum.mIndex);
            }
            if (!objectId)
                return false;

            auto* cellStore = object.getCell();
            if (!cellStore)
            {
                auto scene = MWBase::Environment::get().getWorldScene();
                if (scene)
                    cellStore = scene->getCurrentCell();
            }
            if (!cellStore)
                return false;
            auto canonicalCell = toCanonical(*cellStore->getCell(), *mImpl->mapping);
            if (!canonicalCell)
                return false;

            auto world = MWBase::Environment::get().getWorld();
            if (!world)
                return false;
            const auto playerPtr = world->getPlayerPtr();
            const auto& pos = playerPtr.getRefData().getPosition();
            const auto origin = Position3(static_cast<std::int64_t>(std::round(pos.pos[0] * PositionScale)),
                static_cast<std::int64_t>(std::round(pos.pos[1] * PositionScale)),
                static_cast<std::int64_t>(std::round(pos.pos[2] * PositionScale)));

            if (!mImpl->presentation)
                return false;
            const auto expectedRev = scriptedContainer ? std::optional(ObjectRevision::initial())
                : mImpl->presentation->observedObjectRevision(*objectId);
            if (!expectedRev)
                return explicitlyMapped;

            mImpl->pendingInteraction = ObjectInteractionCapture{ .objectId = *objectId,
                .targetCell = *canonicalCell,
                .interactionOrigin = origin,
                .expectedRevision = *expectedRev,
                .kind = ObjectInteractionKind::Activate,
                .requestedKey = std::nullopt };
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    std::optional<ObjectInteractionCapture> DesktopSemanticInput::captureObjectInteraction() noexcept
    {
        mImpl->ensureInterceptor(this);
        if (!mImpl->pendingInteraction)
            return std::nullopt;
        auto captured = std::move(mImpl->pendingInteraction);
        mImpl->pendingInteraction.reset();
        return captured;
    }

    std::optional<InventoryTransactionCapture> DesktopSemanticInput::captureInventoryTransaction() noexcept
    {
        mImpl->ensureInterceptor(this);
        if (!mImpl->pendingInventoryTransaction)
            return std::nullopt;
        auto captured = std::move(mImpl->pendingInventoryTransaction);
        mImpl->pendingInventoryTransaction.reset();
        Log(Debug::Verbose) << "TES3MP inventory proposal: kind=" << unsigned(captured->kind)
            << " expected_revision=" << captured->expectedInventoryRevision.value();
        return captured;
    }

    std::optional<MeleeAttackCapture> DesktopSemanticInput::captureMeleeAttack() noexcept
    {
        mImpl->ensureInterceptor(this);
        if (!mImpl->pendingMeleeAttack)
            return std::nullopt;
        auto captured = std::move(mImpl->pendingMeleeAttack);
        mImpl->pendingMeleeAttack.reset();
        return captured;
    }

    std::optional<MagicUseCapture> DesktopSemanticInput::captureMagicUse() noexcept
    {
        mImpl->ensureInterceptor(this);
        if (!mImpl->pendingMagicUse)
            return std::nullopt;
        auto captured = std::move(mImpl->pendingMagicUse);
        mImpl->pendingMagicUse.reset();
        return captured;
    }

    std::optional<std::pair<uint64_t, uint64_t>> DesktopSemanticInput::dialogueSpeaker(
        const MWWorld::Ptr& actor) const noexcept
    {
        const auto* presentation = dynamic_cast<const DesktopPresentation*>(mImpl->presentation);
        return presentation ? presentation->dialogueSpeaker(actor) : std::nullopt;
    }

    std::optional<DialogueChoiceId> DesktopSemanticInput::mapDialogueChoice(int localChoice) const noexcept
    {
        if (!mImpl->mapping)
            return std::nullopt;
        const auto found = std::ranges::find(
            mImpl->mapping->dialogueChoices, localChoice, &DesktopDialogueChoiceMapping::localChoice);
        return found == mImpl->mapping->dialogueChoices.end() ? std::nullopt : std::optional(found->id);
    }

    CellTransitionCapture DesktopSemanticInput::captureCellTransition() noexcept
    {
        try
        {
            auto scene = MWBase::Environment::get().getWorldScene();
            auto* current = scene->getCurrentCell();
            if (!scene->hasCellChanged())
                return {};
            mImpl->pendingInteraction.reset();
            mImpl->pendingInventoryTransaction.reset();
            mImpl->pendingMeleeAttack.reset();
            mImpl->pendingMagicUse.reset();
            if (!current)
                return {};
            if (!mImpl->mapping)
                return { ProviderResult::ContentMappingFailed, std::nullopt };
            auto cell = toCanonical(*current->getCell(), *mImpl->mapping);
            if (!cell)
                return { ProviderResult::ContentMappingFailed, std::nullopt };
            return { ProviderResult::Accepted, CellTransition(*cell) };
        }
        catch (...)
        {
            return { ProviderResult::ContentMappingFailed, std::nullopt };
        }
    }

    std::optional<LocomotionIntent> DesktopSemanticInput::samplePlayerControls() noexcept
    {
        try
        {
            auto world = MWBase::Environment::get().getWorld();
            auto input = MWBase::Environment::get().getInputManager();
            const auto player = world->getPlayerPtr();
            const auto& position = player.getRefData().getPosition();
            auto controls = PlayerMovementControls{};
            const auto drawState = player.getClass().getCreatureStats(player).getDrawState();
            controls.drawState = drawState == MWMechanics::DrawState::Weapon ? 1
                : drawState == MWMechanics::DrawState::Spell ? 2 : 0;
            controls.attackIntent = world->getPlayer().localAttackIntent();
            if (!input->controlsDisabled() && input->getControlSwitch("playercontrols"))
            {
                const auto axis = [](float value) {
                    return int16_t(std::isfinite(value) ? std::lround(std::clamp(value, -1.f, 1.f) * 1024) : 0);
                };
                // CharacterController clears MovementSettings after consuming
                // them. Stock Lua controls retain the input axes before that.
                if (const auto* raw = MWBase::Environment::get().getLuaManager()->getActorControls(player))
                {
                    controls.right = axis(raw->mSideMovement); controls.forward = axis(raw->mMovement);
                    controls.vertical = raw->mJump ? 1024 : 0; controls.jump = raw->mJump;
                }
            }
            if (!std::isfinite(position.rot[0]) || !std::isfinite(position.rot[2])) return {};
            const auto* raw = MWBase::Environment::get().getLuaManager()->getActorControls(player);
            const auto& movementSettings = player.getClass().getMovementSettings(player);
            const float pendingPitch = (raw && raw->mChanged) ? raw->mPitchChange : movementSettings.mRotation[0];
            const float pendingYaw = (raw && raw->mChanged) ? raw->mYawChange : movementSettings.mRotation[2];
            constexpr float halfPi = float(std::numbers::pi / 2.0);
            const float pitch = std::clamp(
                position.rot[0] + (std::isfinite(pendingPitch) ? pendingPitch : 0.f), -halfPi, halfPi);
            const float yaw = float(std::remainder(
                double(position.rot[2]) + (std::isfinite(pendingYaw) ? double(pendingYaw) : 0.0),
                2.0 * std::numbers::pi));
            controls.pitch = turnFromOpenMW(pitch);
            auto mechanics = MWBase::Environment::get().getMechanicsManager();
            const auto mode = mechanics->isSneaking(player) ? LocomotionMode::Sneak
                : mechanics->isRunning(player) ? LocomotionMode::Run : LocomotionMode::Walk;
            const bool flying = world->isFlying(player), swimming = world->isSwimming(player);
            const auto stance = raw ? (raw->mSneak && !flying && !swimming ? LocomotionMode::Sneak
                : raw->mRun && !flying ? LocomotionMode::Run : LocomotionMode::Walk) : mode;
            return LocomotionIntent(stance, turnFromOpenMW(yaw), LinearVelocity3(0, 0, 0), {}, {}, controls);
        }
        catch (...) { return {}; }
    }

    std::optional<LocomotionIntent> DesktopSemanticInput::sampleCurrentIntent() noexcept
    {
        try
        {
            auto input = MWBase::Environment::get().getInputManager();
            if (input->controlsDisabled() || !input->getControlSwitch("playercontrols"))
                return LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0));
            auto world = MWBase::Environment::get().getWorld();
            const auto player = world->getPlayerPtr();
            const auto& pos = player.getRefData().getPosition();
            if (!std::isfinite(pos.pos[0]) || !std::isfinite(pos.pos[1]) || !std::isfinite(pos.pos[2])
                || !std::isfinite(pos.rot[0]) || !std::isfinite(pos.rot[1]) || !std::isfinite(pos.rot[2]))
                return LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0));

            const auto position = Position3(static_cast<std::int64_t>(std::round(pos.pos[0] * PositionScale)),
                static_cast<std::int64_t>(std::round(pos.pos[1] * PositionScale)),
                static_cast<std::int64_t>(std::round(pos.pos[2] * PositionScale)));

            const auto orientation
                = Orientation3(turnFromOpenMW(pos.rot[0]), turnFromOpenMW(pos.rot[1]), turnFromOpenMW(pos.rot[2]));
            const auto rootFacing = orientation.z();

            auto mechanics = MWBase::Environment::get().getMechanicsManager();
            LocomotionMode mode = LocomotionMode::Walk;
            if (!world->isOnGround(player))
                mode = LocomotionMode::Jump;
            else if (mechanics->isSneaking(player))
                mode = LocomotionMode::Sneak;
            else if (mechanics->isRunning(player))
                mode = LocomotionMode::Run;

            const auto now = std::chrono::steady_clock::now();
            if (mImpl->lastPosition && mImpl->lastSampleTime)
            {
                const double dt = std::chrono::duration<double>(now - *mImpl->lastSampleTime).count();
                if (dt > 0.5)
                {
                    mImpl->lastVelocity = LinearVelocity3(0, 0, 0);
                    mImpl->lastPosition = osg::Vec3f(pos.pos[0], pos.pos[1], pos.pos[2]);
                    mImpl->lastSampleTime = now;
                }
                else if (dt >= 0.01)
                {
                    const double dx = static_cast<double>(pos.pos[0]) - mImpl->lastPosition->x();
                    const double dy = static_cast<double>(pos.pos[1]) - mImpl->lastPosition->y();
                    const double dz = static_cast<double>(pos.pos[2]) - mImpl->lastPosition->z();
                    constexpr double ServerTickRate = 30.0;
                    const double vx = (dx / dt) / ServerTickRate * PositionScale;
                    const double vy = (dy / dt) / ServerTickRate * PositionScale;
                    const double vz = (dz / dt) / ServerTickRate * PositionScale;
                    mImpl->lastVelocity
                        = LinearVelocity3(roundTiesToEven(vx), roundTiesToEven(vy), roundTiesToEven(vz));
                    mImpl->lastPosition = osg::Vec3f(pos.pos[0], pos.pos[1], pos.pos[2]);
                    mImpl->lastSampleTime = now;
                }
            }
            else
            {
                mImpl->lastPosition = osg::Vec3f(pos.pos[0], pos.pos[1], pos.pos[2]);
                mImpl->lastSampleTime = now;
                mImpl->lastVelocity = LinearVelocity3(0, 0, 0);
            }

            return LocomotionIntent(mode, rootFacing, mImpl->lastVelocity, position, orientation);
        }
        catch (...)
        {
            return LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0));
        }
    }

    class DesktopPresentation::Impl
    {
    public:
        struct Remote
        {
            MWWorld::CellStore* cell = nullptr;
            std::unique_ptr<MWRender::ReplicatedActor> actor;
            RemoteMotionBuffer motion;
            std::optional<SpatialEntitySnapshot> lastObserved;
            std::optional<MonotonicInstant> lastAdvance;
            std::array<std::optional<ItemPrototypeId>, static_cast<std::size_t>(EquipmentSlot::Count)> equipment{};
            bool authoritativeEquipment = false;
            bool werewolf = false;
            std::optional<CharacterAppearance> appearance;

            Remote(MWWorld::CellStore* targetCell, std::unique_ptr<MWRender::ReplicatedActor> targetActor,
                RemoteMotionMetricSink& metrics)
                : cell(targetCell)
                , actor(std::move(targetActor))
                , motion(metrics)
            {
            }
        };

        struct ActorRemote
        {
            MWWorld::CellStore* cell = nullptr;
            std::unique_ptr<MWRender::ReplicatedActor> actor;
            RemoteMotionBuffer motion;
            std::optional<ActorSpatialSnapshot> lastObserved;
            std::optional<MonotonicInstant> lastAdvance;

            ActorRemote(MWWorld::CellStore* targetCell, std::unique_ptr<MWRender::ReplicatedActor> targetActor,
                RemoteMotionMetricSink& metrics)
                : cell(targetCell)
                , actor(std::move(targetActor))
                , motion(metrics)
            {
            }
        };

        struct ObservedDoorPresentation
        {
            TES3MP::DoorState lastDoorState = TES3MP::DoorState::Closed;
            TES3MP::LockState lastLockState = TES3MP::LockState::Unlocked;
            TES3MP::TrapState lastTrapState = TES3MP::TrapState::Disarmed;
            ObjectRevision lastRevision = ObjectRevision::initial();
        };

        struct ObservedInventoryStack
        {
            CanonicalItemStack stack;
            MWWorld::Ptr ptr;
            std::optional<ContainerId> container;
            bool ground = false;
            std::optional<ContainerRevision> containerRevision;
            std::optional<WorldItemRevision> worldItemRevision;
        };

        explicit Impl(RemoteMotionMetricSink& targetMetrics)
            : metrics(targetMetrics)
        {
        }

        std::optional<DesktopContentMapping> mapping;
        RemoteMotionMetricSink& metrics;
        std::map<EntityId, Remote> remotes;
        bool characterBodies = false;
        std::vector<PublicPlayerAppearance> playerAppearances;
        std::map<PlayerId, ESM::NPC> playerBodies;
        std::map<EntityId, ActorRemote> actorRemotes;
        struct LeveledPresentation
        {
            MWWorld::CellStore* cell;
            uint64_t record;
            std::vector<ESM::RefId> equipment;
            std::unique_ptr<MWRender::ReplicatedActor> actor;
            std::optional<MonotonicInstant> lastAdvance;
        };
        std::map<uint64_t, LeveledPresentation> leveledActors;
        struct NativeRemote : ActorRemote
        {
            using ActorRemote::ActorRemote;
            MWWorld::Ptr source;
            std::vector<ESM::RefId> equipment;
            uint64_t tick = 0;
            std::optional<NativeActorMotion> physicalMotion;
        };
        std::map<uint64_t, NativeRemote> nativeRemotes;
        std::map<uint64_t, MWWorld::Ptr> hiddenNativeActors;
        MWWorld::InventoryRecordMap nativeActorRecords;
        std::map<InteractiveObjectId, ObservedDoorPresentation> observedDoors;
        std::map<uint64_t, NativeDoorSnapshot> nativeDoors;
        std::optional<ReliableGroundItemBaseline> presentedGroundBaseline;
        std::map<ItemStackId, ObservedInventoryStack> observedInventoryStacks;
        std::map<ContainerId, ContainerRevision> observedContainerRevisions;
        std::map<ContainerId, uint64_t> observedContainerContacts;
        MWWorld::InventoryRecordMap nativeItemRecords, nativeSoulRecords;
        std::map<ItemStackId, MWWorld::Ptr> presentedGroundItems;
        std::optional<InventoryRevision> observedPlayerInventoryRevision;
        std::optional<ItemStackId> observedPlayerCarriedRightStack;
        std::optional<CanonicalRevision> observedInventoryCanonicalRevision;
        std::optional<LatestWinsCombatSnapshot> combatSnapshot;
        ActorPresentationTimeline actorTimeline;
        std::map<std::pair<uint8_t, uint64_t>, std::tuple<uint64_t, uint64_t, uint8_t>> lastSwingSoundPhase;
        bool localMouseMeleeAwaitingServer = false;
        std::optional<MonotonicInstant> localMouseMeleeSubmittedAt;
        uint64_t localPredictedMeleeAction = 0;
        uint64_t lastSelfMeleeAction = 0;
        std::map<std::tuple<uint8_t, uint64_t, uint64_t, uint64_t>, std::string> renderedProjectiles;
        std::map<std::tuple<uint8_t, uint64_t, uint64_t, uint64_t>, std::string> renderedMagicProjectiles;
        std::map<std::tuple<uint8_t, uint64_t, uint64_t, uint64_t>, std::vector<MWBase::Sound*>> magicBoltSounds;
        std::map<std::tuple<uint8_t, uint64_t, uint64_t, uint64_t>, std::pair<size_t, std::array<float, 4>>> magicBoltAppearance;
        std::vector<DesktopPresentation::ProjectilePoseEvidence> projectileEvidence;
        std::vector<DesktopPresentation::MagicProjectilePoseEvidence> magicProjectileEvidence;
        std::vector<DesktopPresentation::ActorPoseEvidence> poseEvidence;
        std::map<ActiveMagicEffectId, ActiveMagicEffectSnapshot> activeMagicEffects;
        std::map<std::pair<uint8_t, uint64_t>, std::pair<uint64_t, std::vector<std::uint16_t>>> visualLoops;
        bool sessionBootstrapPending = true;
        std::optional<std::string> predictedMagicSource;
        using ReflectionKey = std::tuple<uint8_t, uint64_t, uint64_t, uint8_t, uint64_t, uint64_t, uint64_t, std::string>;
        std::vector<ReflectionKey> presentedReflections;
        std::optional<uint64_t> playerPhysicsCorrection;
        std::uint8_t pendingControlReplaySubsteps = 2;

        void clear() noexcept
        {
            playerPhysicsCorrection.reset();
            characterBodies = false;
            playerAppearances.clear();
            playerBodies.clear();
            sessionBootstrapPending = true;
            predictedMagicSource.reset();
            presentedReflections.clear();
            for (auto& [entity, remote] : remotes)
            {
                (void)entity;
                remote.motion.clear();
            }
            remotes.clear();
            for (auto& [entity, remote] : actorRemotes)
            {
                (void)entity;
                remote.motion.clear();
            }
            actorRemotes.clear();
            for (auto& [id, remote] : nativeRemotes)
                try { if (!remote.source.isEmpty()) MWBase::Environment::get().getWorld()->enable(remote.source); } catch (...) {}
            nativeRemotes.clear();
            for (const auto& [id, ptr] : hiddenNativeActors)
                try { if (ptr.hasLiveReference()) MWBase::Environment::get().getWorld()->enable(ptr); } catch (...) {}
            hiddenNativeActors.clear();
            leveledActors.clear();
            nativeActorRecords.clear();
            observedDoors.clear();
            nativeDoors.clear();
            presentedGroundBaseline.reset();
            try
            {
                auto world = MWBase::Environment::get().getWorld();
                if (world)
                {
                    world->clearDoorAuthority();
                    if (auto* animation = world->getAnimation(world->getPlayerPtr()))
                    {
                        for (const auto& [actor, active] : visualLoops)
                            if (combatSnapshot && actor.first == 1 && actor.second == combatSnapshot->selfPlayerId().value())
                                for (auto effect : active.second)
                                    animation->removeEffect(continuousVisualId(effect));
                        animation->setCommittedMelee({}, 0, 0, 0, 0);
                        animation->setCommittedCast(false, 0, 0, 0, 0);
                        animation->setCommittedKnockout(0, 0);
                        animation->setAlpha(1.f);
                        const auto ptr = world->getPlayerPtr();
                        setParalyzed(ptr.getClass().getCreatureStats(ptr), false);
                        auto& magic = ptr.getClass().getCreatureStats(ptr).getMagicEffects();
                        for (const auto id : {ESM::MagicEffect::Invisibility, ESM::MagicEffect::Chameleon,
                                ESM::MagicEffect::Light, ESM::MagicEffect::NightEye,
                                ESM::MagicEffect::DetectAnimal, ESM::MagicEffect::DetectEnchantment,
                                ESM::MagicEffect::DetectKey, ESM::MagicEffect::Telekinesis,
                                ESM::MagicEffect::Charm, ESM::MagicEffect::WaterBreathing,
                                ESM::MagicEffect::SwiftSwim, ESM::MagicEffect::WaterWalking,
                                ESM::MagicEffect::Burden, ESM::MagicEffect::Feather,
                                ESM::MagicEffect::Jump, ESM::MagicEffect::Levitate,
                                ESM::MagicEffect::SlowFall})
                            magic.add(MWMechanics::EffectKey(id),
                                MWMechanics::EffectParam(-magic.getOrDefault(id).getModifier()));
                        animation->setLightEffect(0.f);
                        world->getRenderingManager()->setNightEyeFactor(0.f);
                        animation->showWeapons(ptr.getClass().getCreatureStats(ptr).getDrawState()
                            == MWMechanics::DrawState::Weapon);
                    }
                    for (const auto& [stack, ptr] : presentedGroundItems)
                    {
                        (void)stack;
                        if (!ptr.isEmpty())
                        {
                            MWBase::Environment::get().getWorldScene()->setCommittedGroundCollision(ptr, false);
                            world->deleteObject(ptr);
                        }
                    }
                }
            }
            catch (...)
            {
            }
            presentedGroundItems.clear();
            observedInventoryStacks.clear();
            observedContainerRevisions.clear();
            observedContainerContacts.clear();
            observedPlayerInventoryRevision.reset();
            observedPlayerCarriedRightStack.reset();
            observedInventoryCanonicalRevision.reset();
            combatSnapshot.reset();
            actorTimeline.clear();
            lastSwingSoundPhase.clear();
            localMouseMeleeAwaitingServer = false;
            localMouseMeleeSubmittedAt.reset();
            localPredictedMeleeAction = 0;
            lastSelfMeleeAction = 0;
            activeMagicEffects.clear();
            visualLoops.clear();
            projectileEvidence.clear();
            magicProjectileEvidence.clear();
            try
            {
                auto world = MWBase::Environment::get().getWorld();
                if (world)
                {
                    world->getPlayer().setServerMeleeBusy(false);
                    (void)world->getPlayer().takeLocalMouseMeleeSubmitted();
                    for (const auto& [key, effect] : renderedProjectiles)
                    {
                        (void)key;
                        world->getRenderingManager()->removeEffect(effect);
                    }
                    for (const auto& [key, effect] : renderedMagicProjectiles)
                    {
                        (void)key;
                        world->getRenderingManager()->removeEffect(effect);
                    }
                    auto sounds = MWBase::Environment::get().getSoundManager();
                    for (const auto& [key, active] : magicBoltSounds)
                        for (auto* sound : active) sounds->stopSound(sound);
                    world->setWeatherAuthority(false);
                    world->setWorldTimeAuthority(false);
                    world->setLeveledActorAuthority(false);
                }
            }
            catch (...)
            {
            }
            renderedProjectiles.clear();
            renderedMagicProjectiles.clear();
            magicBoltSounds.clear();
            magicBoltAppearance.clear();
        }

        void erase(std::map<EntityId, ActorRemote>::iterator iter) noexcept
        {
            iter->second.motion.clear();
            actorRemotes.erase(iter);
        }

        void erase(std::map<EntityId, Remote>::iterator iter) noexcept
        {
            iter->second.motion.clear();
            remotes.erase(iter);
        }

        template<class Record, class Id>
        const Record* characterRecord(Id id) const
        {
            const auto& records = MWBase::Environment::get().getESMStore()->get<Record>();
            if (records.getSize() > 65536) return nullptr;
            const Record* result = nullptr;
            for (const auto& entry : records)
                if (characterRecordId(entry.mId.getRefIdString()) == id.value())
                {
                    const auto* winning = records.search(entry.mId);
                    if (!winning || (result && result->mId != winning->mId)) return nullptr;
                    result = winning;
                }
            return result;
        }

        ProviderResult setPlayerAppearances(bool enabled, std::span<const PublicPlayerAppearance> appearances)
        {
            if (!mapping || appearances.size() > MaximumEquipmentSnapshotPlayers || (!enabled && !appearances.empty()))
                return ProviderResult::ContentMappingFailed;
            if (characterBodies == enabled && std::ranges::equal(appearances, playerAppearances))
                return ProviderResult::Accepted;
            const auto& store = *MWBase::Environment::get().getESMStore();
            const auto* base = store.get<ESM::NPC>().search(refId(mapping->avatarNpc));
            if (!base) return ProviderResult::ContentMappingFailed;
            std::map<PlayerId, ESM::NPC> bodies;
            for (size_t i = 0; i < appearances.size(); ++i)
            {
                const auto& selected = appearances[i];
                const auto& appearance = selected.appearance;
                if (static_cast<unsigned>(appearance.sex) > 1 || (i && appearances[i - 1].player >= selected.player))
                    return ProviderResult::ContentMappingFailed;
                const auto* race = characterRecord<ESM::Race>(appearance.race);
                const auto* head = characterRecord<ESM::BodyPart>(appearance.head);
                const auto* hair = characterRecord<ESM::BodyPart>(appearance.hair);
                const bool female = appearance.sex == CharacterSex::Female;
                if (!MWMechanics::isPlayablePlayerAppearance(race, head, hair, !female))
                    return ProviderResult::ContentMappingFailed;
                auto body = MWMechanics::buildPlayerBody(*base, race->mId, !female, head->mId, hair->mId);
                bodies.emplace(selected.player, std::move(body));
            }
            std::vector<PublicPlayerAppearance> staged(appearances.begin(), appearances.end());
            playerBodies.swap(bodies);
            playerAppearances.swap(staged);
            characterBodies = enabled;
            return ProviderResult::Accepted;
        }

        bool equipmentRecords(const LatestWinsEquipmentSnapshot& snapshot, PlayerId player,
            std::vector<ESM::RefId>& records,
            std::array<std::optional<ItemPrototypeId>, static_cast<std::size_t>(EquipmentSlot::Count)>& slots)
        {
            slots = {};
            const auto member = std::ranges::lower_bound(snapshot.members, player, {}, &PublicEquipmentMember::player);
            if (member == snapshot.members.end() || member->player != player)
                return true;
            slots = member->slots;
            // Public equipment can arrive before the private inventory baseline.
            // Resolve native record identities from the manifest-bound loadout
            // on either path, rather than requiring their arrival order.
            if (nativeItemRecords.empty() && std::ranges::any_of(slots,
                    [&](const auto& item) { return item && !itemMapping(*item); }))
            {
                const auto& store = *MWBase::Environment::get().getESMStore();
                nativeItemRecords = MWWorld::inventoryRecords(store);
                nativeSoulRecords = MWWorld::inventorySoulRecords(store);
            }
            for (std::size_t index = 0; index < slots.size(); ++index)
            {
                const auto& prototype = slots[index];
                if (!prototype)
                    continue;
                const auto* local = itemMapping(*prototype);
                const auto native = nativeItemRecords.find(prototype->value());
                if (!local && native == nativeItemRecords.end())
                    return false;
                records.push_back(native != nativeItemRecords.end() ? native->second : refId(local->record));
            }
            return true;
        }

        ProviderResult applyPublicEquipment(const LatestWinsEquipmentSnapshot& snapshot, MonotonicInstant receivedAt)
        {
            if (!mapping) return ProviderResult::ContentMappingFailed;
            if (nativeItemRecords.empty() && !snapshot.actors.empty())
            {
                const auto& store = *MWBase::Environment::get().getESMStore();
                nativeItemRecords = MWWorld::inventoryRecords(store);
                nativeSoulRecords = MWWorld::inventorySoulRecords(store);
            }
            auto world = MWBase::Environment::get().getWorld();
            for (auto it = hiddenNativeActors.begin(); it != hiddenNativeActors.end();)
                if (std::ranges::find(snapshot.hiddenActors, it->first) == snapshot.hiddenActors.end())
                {
                    if (it->second.hasLiveReference()) world->enable(it->second);
                    it = hiddenNativeActors.erase(it);
                }
                else ++it;
            for (auto id : snapshot.hiddenActors)
            {
                const auto ref = MWWorld::localPlacedRef(id, world->getContentFiles());
                if (!ref) return ProviderResult::ContentMappingFailed;
                auto ptr = findActiveContainer(ref->mIndex, ref->mContentFile);
                if (ptr.isEmpty()) continue; // Retry when the authored cell becomes active.
                if (!ptr.getClass().isNpc()) return ProviderResult::ContentMappingFailed;
                world->disable(ptr);
                hiddenNativeActors.insert_or_assign(id, ptr);
                nativeRemotes.erase(id);
            }
            std::set<uint64_t> desiredSpawns;
            std::vector<const ReliableGroundItemBaseline*> areas;
            if (presentedGroundBaseline)
            {
                areas.push_back(&*presentedGroundBaseline);
                for (const auto& neighbor : presentedGroundBaseline->neighbors) areas.push_back(&neighbor);
            }
            for (const auto* area : areas)
                for (const auto& spawn : area->actorSpawns) if (spawn.record) desiredSpawns.insert(spawn.placement);
            std::erase_if(leveledActors, [&](const auto& entry) { return !desiredSpawns.contains(entry.first); });
            for (const auto* area : areas)
            {
                if (area->actorSpawns.empty()) continue;
                auto* cell = resolveCell(area->cell, *mapping);
                auto scene = MWBase::Environment::get().getWorldScene();
                if (!cell || !scene) return ProviderResult::ContentMappingFailed;
                if (!scene->getActiveCells().contains(cell)) continue;
                std::map<uint64_t, MWWorld::Ptr> markers;
                cell->forEachType<ESM::CreatureLevList>([&](const MWWorld::Ptr& ptr) {
                    const auto id = MWWorld::placedRefId(ptr.getCellRef().getRefNum(), world->getContentFiles());
                    if (id) markers.emplace(*id, ptr);
                    return true;
                });
                if (nativeActorRecords.empty()) nativeActorRecords = MWWorld::actorRecords(*MWBase::Environment::get().getESMStore());
                for (const auto& spawn : area->actorSpawns)
                {
                    // Dynamic actors have no content placement or local gameplay
                    // instance. The reliable spawn domain owns their existence;
                    // the ordinary native actor stream owns motion and combat.
                    if ((spawn.placement >> 62) == 3)
                    {
                        const auto record = nativeActorRecords.find(spawn.record);
                        if (record == nativeActorRecords.end()) return ProviderResult::ContentMappingFailed;
                        const auto equipment = std::ranges::find(snapshot.actors, spawn.placement,
                            [](const auto& member) { return member.actor.value(); });
                        const auto motion = std::ranges::find(snapshot.motions, spawn.placement, &NativeActorMotion::placement);
                        // Reliable membership and latest-wins state can arrive in
                        // either order. Wait for a complete presentation baseline.
                        if (equipment == snapshot.actors.end() || motion == snapshot.motions.end()) continue;
                        if (nativeItemRecords.empty()) nativeItemRecords = MWWorld::inventoryRecords(*MWBase::Environment::get().getESMStore());
                        std::vector<ESM::RefId> appearance;
                        for (size_t slot = 0; slot < equipment->slots.size(); ++slot)
                            if (equipment->slots[slot])
                            {
                                const auto item = nativeItemRecords.find(equipment->slots[slot]->value());
                                if (item == nativeItemRecords.end()) return ProviderResult::ContentMappingFailed;
                                appearance.push_back(item->second);
                            }
                        auto remote = nativeRemotes.find(spawn.placement);
                        if (remote != nativeRemotes.end() && (remote->second.cell != cell
                            || remote->second.actor->ptr().getCellRef().getRefId() != record->second
                            || remote->second.equipment != appearance
                            || !remote->second.actor->ptr().getRefData().getBaseNode()))
                        { nativeRemotes.erase(remote); remote = nativeRemotes.end(); }
                        if (remote == nativeRemotes.end())
                        {
                            ESM::Position position{};
                            std::copy(motion->position.begin(), motion->position.end(), position.pos);
                            position.rot[2] = motion->yaw;
                            auto [created, actor] = MWRender::ReplicatedActor::create(*world->getRenderingManager(),
                                *MWBase::Environment::get().getESMStore(), record->second, *cell,
                                position, std::span<const ESM::RefId>(appearance));
                            if (!MWRender::replicatedActorResultAccepted(created) || !actor) return mapReplicatedActorResult(created);
                            remote = nativeRemotes.try_emplace(spawn.placement, cell, std::move(actor), metrics).first;
                            remote->second.equipment = std::move(appearance);
                            if (combatSnapshot)
                            {
                                const auto combat = std::ranges::find_if(combatSnapshot->actors(),
                                    [&](const auto& state) { return state.actorId.value() == spawn.placement; });
                                if (combat != combatSnapshot->actors().end()
                                    && applyNativeActorCombat(*remote->second.actor, *combat) != ProviderResult::Accepted)
                                    return ProviderResult::PresentationFailed;
                            }
                        }
                        if (motion->tick > remote->second.tick)
                        {
                            if (!remote->second.motion.observe(*motion, area->cell, receivedAt)) return ProviderResult::PresentationFailed;
                            remote->second.tick = motion->tick;
                            remote->second.physicalMotion = *motion;
                        }
                        continue;
                    }
                    const auto marker = markers.find(spawn.placement);
                    if (marker == markers.end()) return ProviderResult::ContentMappingFailed;
                    static_cast<const MWClass::CreatureLevList&>(marker->second.getClass()).suppressLocalSpawn(marker->second);
                    if (!spawn.record) continue;
                    const auto record = nativeActorRecords.find(spawn.record);
                    const auto equipment = std::ranges::find(snapshot.actors, spawn.placement,
                        [](const auto& member) { return member.actor.value(); });
                    if (record == nativeActorRecords.end() || equipment == snapshot.actors.end())
                        return ProviderResult::ContentMappingFailed;
                    std::vector<ESM::RefId> records;
                    for (size_t slot = 0; slot < equipment->slots.size(); ++slot)
                        if (equipment->slots[slot])
                        {
                            const auto item = nativeItemRecords.find(equipment->slots[slot]->value());
                            if (item == nativeItemRecords.end()) return ProviderResult::ContentMappingFailed;
                            records.push_back(item->second);
                        }
                    const auto found = leveledActors.find(spawn.placement);
                    if (found != leveledActors.end() && found->second.cell == cell && found->second.record == spawn.record
                        && found->second.equipment == records && found->second.actor->ptr().getRefData().getBaseNode()) continue;
                    leveledActors.erase(spawn.placement);
                    auto [result, actor] = MWRender::ReplicatedActor::create(*world->getRenderingManager(),
                        *MWBase::Environment::get().getESMStore(), record->second, *cell,
                        marker->second.getCellRef().getPosition(), std::span<const ESM::RefId>(records),
                        marker->second.getCellRef().getScale());
                    if (!MWRender::replicatedActorResultAccepted(result) || !actor) return mapReplicatedActorResult(result);
                    leveledActors.emplace(spawn.placement, LeveledPresentation{cell, spawn.record, std::move(records), std::move(actor)});
                }
            }
            for (auto it=nativeRemotes.begin(); it!=nativeRemotes.end();)
            {
                if (((it->first >> 62) == 3 && !desiredSpawns.contains(it->first))
                    || std::ranges::none_of(snapshot.motions, [&](const auto& motion) { return motion.placement == it->first; }))
                {
                    if (!it->second.source.isEmpty()) world->enable(it->second.source);
                    it=nativeRemotes.erase(it);
                }
                else ++it;
            }
            for (const auto& member : snapshot.actors)
            {
                if (desiredSpawns.contains(member.actor.value()) || (member.actor.value() >> 62) == 3) continue;
                const auto ref = MWWorld::localPlacedRef(member.actor.value(), world->getContentFiles());
                if (!ref) return ProviderResult::ContentMappingFailed;
                auto ptr = findActiveContainer(ref->mIndex, ref->mContentFile);
                // A not-yet-active reference is retried on subsequent snapshots.
                if (ptr.isEmpty()) continue;
                if (!ptr.getClass().isActor() || !ptr.getCell()
                    || ptr.getClass().getCreatureStats(ptr).isDead())
                    return ProviderResult::ContentMappingFailed;
                std::vector<std::pair<int, ESM::RefId>> records;
                for (size_t slot = 0; slot < member.slots.size(); ++slot)
                    if (member.slots[slot])
                    {
                        const auto record = nativeItemRecords.find(member.slots[slot]->value());
                        if (record == nativeItemRecords.end()) return ProviderResult::ContentMappingFailed;
                        records.emplace_back(static_cast<int>(slot), record->second);
                    }
                const auto motion = std::ranges::find(snapshot.motions, member.actor.value(), &NativeActorMotion::placement);
                if (motion != snapshot.motions.end())
                {
                    const auto cell = toCanonical(*ptr.getCell()->getCell(), *mapping);
                    if (!cell) return ProviderResult::ContentMappingFailed;
                    std::vector<ESM::RefId> appearance;
                    for (const auto& [slot, record] : records)
                        appearance.push_back(record);
                    auto remote=nativeRemotes.find(motion->placement);
                    const auto corpseId = ContainerId::fromValue(motion->placement);
                    const bool presentedCorpse = corpseId && observedContainerRevisions.contains(*corpseId);
                    if (remote != nativeRemotes.end() && (remote->second.cell != ptr.getCell()
                        || (!presentedCorpse && remote->second.equipment != appearance)
                        || !remote->second.actor->ptr().getRefData().getBaseNode()))
                    { world->enable(remote->second.source); nativeRemotes.erase(remote); remote=nativeRemotes.end(); }
                    if (remote == nativeRemotes.end())
                    {
                        ESM::Position position=ptr.getRefData().getPosition();
                        std::copy(motion->position.begin(),motion->position.end(),position.pos); position.rot[2]=motion->yaw;
                        auto [created, actor] = MWRender::ReplicatedActor::create(*world->getRenderingManager(),
                            *MWBase::Environment::get().getESMStore(), ptr.getCellRef().getRefId(), *ptr.getCell(),
                            position, std::span<const ESM::RefId>(appearance), ptr.getCellRef().getScale());
                        if (!MWRender::replicatedActorResultAccepted(created) || !actor) return mapReplicatedActorResult(created);
                        remote=nativeRemotes.try_emplace(motion->placement,ptr.getCell(),std::move(actor),metrics).first;
                        remote->second.source=ptr; remote->second.equipment=std::move(appearance);
                        world->disable(ptr);
                        // Combat may arrive before the appearance/motion baseline.
                        // A replacement body must immediately sample that committed
                        // state, even if the next combat packet is lost or delayed.
                        if (combatSnapshot)
                        {
                            const auto combat = std::ranges::find_if(combatSnapshot->actors(),
                                [&](const auto& state) { return state.actorId.value() == member.actor.value(); });
                            if (combat != combatSnapshot->actors().end()
                                && applyNativeActorCombat(*remote->second.actor, *combat) != ProviderResult::Accepted)
                                return ProviderResult::PresentationFailed;
                        }
                    }
                    if (motion->tick > remote->second.tick)
                    {
                        if (!remote->second.motion.observe(*motion,*cell,receivedAt)) return ProviderResult::PresentationFailed;
                        remote->second.tick=motion->tick;
                        remote->second.physicalMotion = *motion;
                    }
                    continue;
                }
                if (ptr.getClass().hasInventoryStore(ptr))
                    ptr.getClass().getInventoryStore(ptr).applyAuthoritativeAppearance(records,
                        *MWBase::Environment::get().getESMStore(), world->getLocalScripts(),
                        *MWBase::Environment::get().getWorldModel());
                else
                {
                    if (!records.empty()) return ProviderResult::ContentMappingFailed;
                    ptr.getClass().getContainerStore(ptr).clearAuthoritative(world->getLocalScripts());
                }
                // Never register appearance items as observed inventory stacks
                // or grant the living owner a container transfer revision.
            }
            for (auto& [entity, remote] : remotes)
            {
                (void)entity;
                if (!remote.lastObserved)
                    continue;
                std::vector<ESM::RefId> records;
                std::array<std::optional<ItemPrototypeId>, static_cast<std::size_t>(EquipmentSlot::Count)> slots;
                if (!equipmentRecords(snapshot, remote.lastObserved->playerId(), records, slots))
                    return ProviderResult::ContentMappingFailed;
                if (remote.authoritativeEquipment && remote.equipment == slots)
                    continue;
                auto [actorResult, actor]
                    = MWRender::ReplicatedActor::create(*MWBase::Environment::get().getWorld()->getRenderingManager(),
                        *MWBase::Environment::get().getESMStore(), refId(mapping->avatarNpc), *remote.cell,
                        toOpenMW(remote.lastObserved->transform()), std::span<const ESM::RefId>(records), 1.f,
                        characterBodies ? &playerBodies.at(remote.lastObserved->playerId()) : nullptr,
                        remote.werewolf);
                const auto mapped = mapReplicatedActorResult(actorResult);
                if (mapped != ProviderResult::Accepted || !actor)
                    return mapped;
                if (remote.actor && !MWRender::replicatedActorResultAccepted(actor->preserveLocomotionFrom(*remote.actor)))
                    return ProviderResult::PresentationFailed;
                remote.actor = std::move(actor);
                if (combatSnapshot && applyRemotePlayerCombat(*remote.actor,
                        remote.lastObserved->playerId(), *combatSnapshot) != ProviderResult::Accepted)
                    return ProviderResult::PresentationFailed;
                remote.equipment = slots;
                remote.authoritativeEquipment = true;
            }
            return ProviderResult::Accepted;
        }

        ProviderResult apply(const LatestWinsSnapshot& snapshot, std::span<const ObservedPlayer> observedPlayers,
            bool allowLocalCellCorrection, MonotonicInstant receivedAt,
            const std::optional<LocalLocomotionReconciliation>& localReconciliation)
        {
            if (!mapping)
                return ProviderResult::ContentMappingFailed;
            const auto& content = *mapping;
            const auto self = std::ranges::find_if(snapshot.view().entries(), [&](const auto& entry) {
                return entry.playerId() == snapshot.header().targetPlayerId()
                    && entry.entityId() == snapshot.header().targetEntityId();
            });
            if (self == snapshot.view().entries().end())
                return ProviderResult::PresentationFailed;

            const Transform& localRoot = localReconciliation ? localReconciliation->root : self->transform();
            if (localReconciliation) playerPhysicsCorrection.reset();
            auto* targetCell = resolveCell(localRoot.cell(), content);
            if (!targetCell)
                return ProviderResult::ContentMappingFailed;

            auto world = MWBase::Environment::get().getWorld();
            auto scene = MWBase::Environment::get().getWorldScene();
            const auto selfPosition = toOpenMW(localRoot);
            auto player = world->getPlayerPtr();
            const bool seamlessExterior = player.getCell() && targetCell
                && player.getCell()->isExterior() && targetCell->isExterior()
                && player.getCell()->getCell()->getWorldSpace() == targetCell->getCell()->getWorldSpace()
                && scene && scene->isCellActive(*targetCell);
            if (!allowLocalCellCorrection && player.getCell() != targetCell)
            {
                if (!seamlessExterior)
                    clear();
                return ProviderResult::Accepted;
            }
            if (allowLocalCellCorrection && player.getCell() != targetCell)
            {
                if (seamlessExterior)
                {
                    world->setLeveledActorAuthority(true);
                    if (!(localReconciliation && localReconciliation->physics)
                        || sessionBootstrapPending || localReconciliation->hardDiscontinuity)
                    {
                        world->moveObject(player, selfPosition.asVec3());
                        world->rotateObject(player, selfPosition.asRotationVec3());
                        player = world->getPlayerPtr();
                        targetCell = player.getCell();
                        sessionBootstrapPending = false;
                    }
                }
                else
                {
                    clear();
                    world->setLeveledActorAuthority(true);
                    world->changeToCell(targetCell->getCell()->getId(), selfPosition, false, false);
                    player = world->getPlayerPtr();
                    // With adjustPlayerPos disabled, changing cells retains the old
                    // position. Install the confirmed pose before creating remotes;
                    // otherwise exterior streaming unloads their new cell again.
                    world->moveObject(player, selfPosition.asVec3());
                    world->rotateObject(player, selfPosition.asRotationVec3());
                    targetCell = player.getCell();
                    sessionBootstrapPending = false;
                }
            }
            else if (player.getCell() == targetCell)
            {
                world->setLeveledActorAuthority(true);
                // Respawn and same-cell teleports change the authority epoch
                // without changing cells. Install that committed discontinuity
                // once, just as for the initial session pose.
                if (sessionBootstrapPending || (allowLocalCellCorrection
                        && localReconciliation && localReconciliation->hardDiscontinuity))
                {
                    world->moveObject(player, selfPosition.asVec3());
                    world->rotateObject(player, selfPosition.asRotationVec3());
                    sessionBootstrapPending = false;
                }
                const auto& local = player.getRefData().getPosition();
                if (localReconciliation && !localReconciliation->physics)
                    (void)metrics.tryRecord({ MovementMetricKey::LocalCorrectionDistanceQuanta,
                    movementCorrectionDistanceQuanta(localRoot.position(),
                        static_cast<double>(local.pos[0]) * PositionScale,
                        static_cast<double>(local.pos[1]) * PositionScale,
                        static_cast<double>(local.pos[2]) * PositionScale) });
            }

            if (localReconciliation && localReconciliation->physics)
            {
                const auto& physics = *localReconciliation->physics;
                const auto& root = localReconciliation->root.position();
                float correctionDistance = 0.f;
                MWPhysics::ActorReplayState frame{
                    {float(double(root.x()) / PositionScale), float(double(root.y()) / PositionScale), float(double(root.z()) / PositionScale)},
                    {physics.inertia[0], physics.inertia[1], physics.inertia[2]},
                    {physics.lastStuckPosition[0], physics.lastStuckPosition[1], physics.lastStuckPosition[2]},
                    physics.stuckFrames, physics.grounded, physics.slope, physics.walkingOnWater,
                    localReconciliation->hardDiscontinuity, &correctionDistance};
                auto& stats = player.getClass().getNpcStats(player);
                stats.setTimeToStartDrowning(physics.breath);
                const auto& effects = stats.getMagicEffects();
                const auto magnitude = [&](ESM::RefId id) { return effects.getOrDefault(id).getMagnitude(); };
                const auto setting = [&](const char* id) { return world->getStore().get<ESM::GameSetting>().find(id)->mValue.getFloat(); };
                const float strength = stats.getAttribute(ESM::Attribute::Strength).getModified();
                const float weight = std::max(0.f, player.getClass().getInventoryStore(player).getWeight()
                    - magnitude(ESM::MagicEffect::Feather) + magnitude(ESM::MagicEffect::Burden));
                const float encumbrance = MWClass::normalizedEncumbrance(weight, strength * setting("fEncumbranceStrMult"));
                const bool inert = physics.blocked || encumbrance > 1.f || stats.isParalyzed() || stats.getKnockedDown() || stats.isDead();
                float xyScale = player.getCellRef().getScale();
                if (!Settings::game().mNormaliseRaceSpeed)
                {
                    const auto& npc = *player.get<ESM::NPC>()->mBase;
                    const auto& race = *world->getStore().get<ESM::Race>().find(npc.mRace);
                    xyScale *= npc.isMale() ? race.mData.mMaleWeight : race.mData.mFemaleWeight;
                }
                std::vector<MWPhysics::ActorReplayInput> replay;
                replay.reserve(localReconciliation->physicsReplay.size());
                bool jumpLatched = physics.jumpHeld;
                for (const auto& input : localReconciliation->physicsReplay)
                {
                    const auto& intent = input.intent();
                    const auto& controls = *intent.controls();
                    const bool jumpRequested = controls.jump && (!jumpLatched || controls.vertical > 0);
                    jumpLatched = controls.jump;
                    const bool running = intent.mode() == LocomotionMode::Run, sneaking = intent.mode() == LocomotionMode::Sneak;
                    const auto speeds = MWClass::npcMovementProfile(stats.getAttribute(ESM::Attribute::Speed).getModified(),
                        stats.getSkill(ESM::Skill::Athletics).getModified(), stats.getSkill(ESM::Skill::Acrobatics).getModified(),
                        encumbrance, stats.getFatigueTerm(world->getStore()), magnitude(ESM::MagicEffect::SwiftSwim),
                        magnitude(ESM::MagicEffect::Levitate), magnitude(ESM::MagicEffect::Jump), running, sneaking,
                        stats.isWerewolf() && running && stats.getDrawState() == MWMechanics::DrawState::Nothing, inert, setting,
                        Constants::GravityConst * Constants::UnitsPerMeter);
                    const auto radians = [](Turn32 turn) { return float(-double(std::bit_cast<int32_t>(turn.value()))
                        / 4294967296.0 * 6.283185307179586); };
                    replay.push_back({{float(controls.right) / 1024, float(controls.forward) / 1024, float(controls.vertical) / 1024},
                        {radians(controls.pitch), radians(intent.rootFacing())}, speeds.walk, speeds.swim, speeds.fly,
                        speeds.jump, speeds.airControl, jumpRequested, sneaking, xyScale});
                }
                std::vector<MWPhysics::ActorReplayBody> bodies;
                const auto sameWorld = [&](const MWWorld::Ptr& body) {
                    return body.getCell() == player.getCell()
                        || (body.getCell() && body.getCell()->isExterior() && player.getCell()->isExterior());
                };
                for (const auto& [id, remote] : remotes) if (remote.actor && remote.lastObserved && sameWorld(remote.actor->ptr()))
                {
                    const auto latest = std::ranges::find(snapshot.view().entries(), remote.lastObserved->playerId(),
                        &SpatialEntitySnapshot::playerId);
                    if (latest == snapshot.view().entries().end()) continue;
                    const auto pose = toOpenMW(latest->transform());
                    bodies.push_back({&remote.actor->ptr(), pose.asVec3(), pose.rot[2]});
                }
                for (const auto& [id, remote] : nativeRemotes)
                    if (remote.actor && remote.physicalMotion && sameWorld(remote.actor->ptr()))
                    {
                        const auto& motion = *remote.physicalMotion;
                        bodies.push_back({&remote.actor->ptr(), {motion.position[0], motion.position[1], motion.position[2]}, motion.yaw});
                    }
                frame.bodies = bodies;
                frame.lastInputSubsteps = pendingControlReplaySubsteps;
                if (!world->reconcilePlayerMovement(frame, replay)) return ProviderResult::PresentationFailed;
                if (!localReconciliation->hardDiscontinuity)
                {
                    playerPhysicsCorrection = uint64_t(std::llround(double(correctionDistance) * PositionScale));
                    (void)metrics.tryRecord({MovementMetricKey::LocalCorrectionDistanceQuanta, *playerPhysicsCorrection});
                }
            }

            std::array<std::optional<EntityId>, MWRender::MaximumReplicatedActors> desired;
            std::size_t desiredCount = 0;
            for (const auto& observed : observedPlayers)
            {
                if (observed.playerId == snapshot.header().targetPlayerId()
                    && observed.entityId == snapshot.header().targetEntityId())
                    continue;
                const auto entry = std::ranges::find_if(snapshot.view().entries(), [&](const auto& candidate) {
                    return candidate.playerId() == observed.playerId && candidate.entityId() == observed.entityId;
                });
                if (entry == snapshot.view().entries().end()
                    || !sharesCellNeighborhood(entry->transform().cell(), self->transform().cell()))
                    continue;
                auto* remoteCell = resolveCell(entry->transform().cell(), content);
                if (!remoteCell) return ProviderResult::ContentMappingFailed;
                if (entry->appearanceId() != content.appearanceId)
                    return ProviderResult::ContentMappingFailed;
                const auto body = playerBodies.find(observed.playerId);
                if (characterBodies && body == playerBodies.end()) continue;
                std::optional<CharacterAppearance> appearance;
                if (characterBodies)
                    appearance = std::ranges::find(playerAppearances, observed.playerId, &PublicPlayerAppearance::player)->appearance;
                if (desiredCount == desired.size())
                    return ProviderResult::PresentationFailed;
                desired[desiredCount++].emplace(observed.entityId);
                auto found = remotes.find(observed.entityId);
                const auto position = toOpenMW(entry->transform());
                if (found == remotes.end() || found->second.cell != remoteCell
                    || found->second.appearance != appearance
                    || !found->second.actor->ptr().getRefData().getBaseNode())
                {
                    if (found != remotes.end())
                        erase(found);
                    auto [actorResult, actor] = MWRender::ReplicatedActor::create(*world->getRenderingManager(),
                        *MWBase::Environment::get().getESMStore(), refId(content.avatarNpc), *remoteCell, position,
                        characterBodies ? std::optional(std::span<const ESM::RefId>{}) : std::nullopt,
                        1.f, characterBodies ? &body->second : nullptr);
                    const ProviderResult mappedResult = mapReplicatedActorResult(actorResult);
                    if (mappedResult != ProviderResult::Accepted || !actor)
                    {
                        Log(Debug::Error)
                            << "TES3MP replicated actor create failed: entity=" << observed.entityId.value()
                            << " result=" << replicatedActorResultName(actorResult);
                        return mappedResult;
                    }
                    found = remotes.try_emplace(observed.entityId, remoteCell, std::move(actor), metrics).first;
                    found->second.appearance = appearance;
                    // Movement/equipment and combat have independent delivery order.
                    // New bodies must sample the retained pose immediately.
                    if (combatSnapshot && applyRemotePlayerCombat(*found->second.actor,
                            observed.playerId, *combatSnapshot) != ProviderResult::Accepted)
                        return ProviderResult::PresentationFailed;
                }
                if (found->second.lastObserved
                    && entry->entityRevision() == found->second.lastObserved->entityRevision())
                {
                    if (!sameReplicatedState(*entry, *found->second.lastObserved))
                    {
                        Log(Debug::Error)
                            << "TES3MP replicated actor contradictory same-revision observation: entity="
                            << observed.entityId.value() << " revision=" << entry->entityRevision().value();
                        return ProviderResult::PresentationFailed;
                    }
                    continue;
                }
                if (!found->second.motion.observe(*entry, receivedAt))
                {
                    Log(Debug::Error) << "TES3MP replicated actor motion observation rejected: entity="
                                      << observed.entityId.value() << " revision=" << entry->entityRevision().value()
                                      << " tick=" << entry->serverTick().value();
                    return ProviderResult::PresentationFailed;
                }
                found->second.lastObserved = *entry;
            }
            for (auto iter = remotes.begin(); iter != remotes.end();)
                if (std::find_if(desired.begin(), desired.begin() + desiredCount,
                        [&](const auto& value) { return value && *value == iter->first; })
                    == desired.begin() + desiredCount)
                {
                    iter->second.motion.clear();
                    iter = remotes.erase(iter);
                }
                else
                    ++iter;
            return ProviderResult::Accepted;
        }

        ProviderResult applyActors(const LatestWinsActorSnapshot& snapshot,
            std::span<const ActorInterestMember> observedActors, MonotonicInstant receivedAt)
        {
            if (!mapping)
                return ProviderResult::ContentMappingFailed;
            const auto& content = *mapping;
            std::array<std::optional<EntityId>, MaximumActorInterestMembers> desired;
            std::size_t desiredCount = 0;
            for (const auto& observed : observedActors)
            {
                const auto entry = std::ranges::find_if(snapshot.view().entries(), [&](const auto& candidate) {
                    return candidate.actorId() == observed.actorId && candidate.entityId() == observed.entityId
                        && candidate.prototypeId() == observed.prototypeId;
                });
                if (entry == snapshot.view().entries().end())
                    return ProviderResult::PresentationFailed;
                const auto prototype = std::ranges::lower_bound(
                    content.actorPrototypes, observed.prototypeId, {}, &DesktopActorPrototypeMapping::id);
                if (prototype == content.actorPrototypes.end() || prototype->id != observed.prototypeId)
                    return ProviderResult::ContentMappingFailed;
                auto* targetCell = resolveCell(entry->transform().cell(), content);
                if (!targetCell)
                    return ProviderResult::ContentMappingFailed;
                if (desiredCount == desired.size())
                    return ProviderResult::PresentationFailed;
                desired[desiredCount++].emplace(observed.entityId);
                auto found = actorRemotes.find(observed.entityId);
                const auto position = toOpenMW(entry->transform());
                if (found == actorRemotes.end() || found->second.cell != targetCell)
                {
                    if (found != actorRemotes.end())
                        erase(found);
                    if (remotes.size() + actorRemotes.size() >= MWRender::MaximumReplicatedActors)
                        continue;
                    auto [actorResult, actor] = MWRender::ReplicatedActor::create(
                        *MWBase::Environment::get().getWorld()->getRenderingManager(),
                        *MWBase::Environment::get().getESMStore(), refId(prototype->record), *targetCell, position);
                    const auto mapped = mapReplicatedActorResult(actorResult);
                    if (mapped != ProviderResult::Accepted || !actor)
                        return mapped;
                    found = actorRemotes.try_emplace(observed.entityId, targetCell, std::move(actor), metrics).first;
                }
                if (found == actorRemotes.end())
                    continue;
                if (found->second.lastObserved
                    && entry->entityRevision() == found->second.lastObserved->entityRevision())
                {
                    if (!sameReplicatedState(*entry, *found->second.lastObserved))
                        return ProviderResult::PresentationFailed;
                    continue;
                }
                if (!found->second.motion.observe(*entry, receivedAt))
                    return ProviderResult::PresentationFailed;
                found->second.lastObserved = *entry;
                if (combatSnapshot)
                {
                    const auto combat = std::ranges::lower_bound(
                        combatSnapshot->actors(), observed.actorId, {}, &ActorCombatSnapshot::actorId);
                    if (combat != combatSnapshot->actors().end() && combat->actorId == observed.actorId
                        && !replicatedActorResultAccepted(found->second.actor->setDead(combat->dead)))
                        return ProviderResult::PresentationFailed;
                }
            }
            if (snapshot.view().entries().size() != observedActors.size())
                return ProviderResult::PresentationFailed;
            for (auto iter = actorRemotes.begin(); iter != actorRemotes.end();)
                if (std::find_if(desired.begin(), desired.begin() + desiredCount,
                        [&](const auto& value) { return value && *value == iter->first; })
                    == desired.begin() + desiredCount)
                {
                    iter->second.motion.clear();
                    iter = actorRemotes.erase(iter);
                }
                else
                    ++iter;
            return ProviderResult::Accepted;
        }

        void appendMeleeTargets(std::vector<MWWorld::Ptr>& targets) const
        {
            for (const auto& [entity, remote] : remotes)
            {
                (void)entity;
                if (remote.actor)
                    targets.push_back(remote.actor->ptr());
            }
            for (const auto& [entity, remote] : actorRemotes)
            {
                (void)entity;
                if (remote.actor)
                    targets.push_back(remote.actor->ptr());
            }
            for (const auto& [placement, remote] : nativeRemotes)
            {
                (void)placement;
                if (remote.actor) targets.push_back(remote.actor->ptr());
            }
        }

        bool activateReplicatedNpc(const MWWorld::Ptr& target, const MWWorld::Ptr& player) const
        {
            if (std::ranges::any_of(remotes, [&](const auto& entry) {
                    return entry.second.actor && entry.second.actor->ptr() == target;
                }) || std::ranges::any_of(actorRemotes, [&](const auto& entry) {
                    return entry.second.actor && entry.second.actor->ptr() == target;
                })) return true;
            const auto remote = std::ranges::find_if(nativeRemotes, [&](const auto& entry) {
                return entry.second.actor && entry.second.actor->ptr() == target;
            });
            if (remote == nativeRemotes.end()) return false;
            // The replica is presentation owned. Corpse UI may use only its
            // installed authoritative container; living actors may only talk.
            if (!combatSnapshot)
                return true;
            const auto id = ActorId::fromValue(remote->first);
            if (!id) return true;
            const auto state = std::ranges::lower_bound(combatSnapshot->actors(), *id,
                {}, &ActorCombatSnapshot::actorId);
            if (state == combatSnapshot->actors().end() || state->actorId != *id)
                return true;
            if (state->dead)
            {
                if (containerId(target))
                    MWBase::Environment::get().getWindowManager()->pushGuiMode(MWGui::GM_Container, target);
                return true;
            }
            if (target.getType() != ESM::NPC::sRecordId) return true;
            const auto* coordinator = MWBase::Environment::get().getMultiplayerCoordinator();
            const MWWorld::Ptr speaker
                = (!coordinator || !coordinator->ownsPersonalDialogue()) && !remote->second.source.isEmpty()
                ? remote->second.source
                : target;
            auto action = speaker.getClass().activate(speaker, player);
            if (dynamic_cast<MWWorld::ActionTalk*>(action.get())) action->execute(player);
            return true;
        }

        std::optional<MeleeAttackCapture> captureMeleeAttack(
            const MWWorld::Ptr& victim, float attackStrength, int attackType) const
        {
            if (!combatSnapshot || !std::isfinite(attackStrength) || attackStrength < 0.f || attackStrength > 1.f)
                return std::nullopt;
            MeleeAttackType type;
            if (attackType == ESM::Weapon::AT_Chop)
                type = MeleeAttackType::Chop;
            else if (attackType == ESM::Weapon::AT_Slash)
                type = MeleeAttackType::Slash;
            else if (attackType == ESM::Weapon::AT_Thrust)
                type = MeleeAttackType::Thrust;
            else
                return std::nullopt;

            std::optional<ActorId> target;
            std::optional<PlayerId> targetPlayer;
            CombatRevision targetRevision = CombatRevision::initial();
            if (!victim.isEmpty())
            {
                const auto peer = std::ranges::find_if(remotes,
                    [&](const auto& entry) { return entry.second.actor && entry.second.actor->ptr() == victim; });
                if (peer != remotes.end() && peer->second.lastObserved)
                {
                    targetPlayer = peer->second.lastObserved->playerId();
                    const auto combat = std::ranges::lower_bound(
                        combatSnapshot->players(), *targetPlayer, {}, &PlayerCombatSnapshot::playerId);
                    if (combat == combatSnapshot->players().end() || combat->playerId != *targetPlayer || combat->dead)
                        return std::nullopt;
                    targetRevision = combat->combatRevision;
                    MWBase::Environment::get().getWindowManager()->setEnemy(victim);
                }
                else
                {
                    const auto remote = std::ranges::find_if(actorRemotes,
                        [&](const auto& entry) { return entry.second.actor && entry.second.actor->ptr() == victim; });
                    if (remote != actorRemotes.end() && remote->second.lastObserved)
                        target = remote->second.lastObserved->actorId();
                    else
                    {
                        const auto native = std::ranges::find_if(nativeRemotes,
                            [&](const auto& entry) { return entry.second.actor && entry.second.actor->ptr() == victim; });
                        if (native == nativeRemotes.end()) return std::nullopt;
                        target = ActorId::fromValue(native->first);
                        if (!target) return std::nullopt;
                    }
                    const auto combat
                        = std::ranges::lower_bound(combatSnapshot->actors(), *target, {}, &ActorCombatSnapshot::actorId);
                    if (combat == combatSnapshot->actors().end() || combat->actorId != *target || combat->dead)
                        return std::nullopt;
                    targetRevision = combat->combatRevision;
                    MWBase::Environment::get().getWindowManager()->setEnemy(victim);
                }
            }
            return MeleeAttackCapture{ target, combatSnapshot->serverTick(), combatSnapshot->selfCombatRevision(),
                targetRevision, type, attackStrength, std::nullopt, targetPlayer };
        }

        std::optional<MeleeAttackCapture> captureRangedAttack(float attackStrength) const
        {
            if (!combatSnapshot || !std::isfinite(attackStrength) || attackStrength < 0.f || attackStrength > 1.f)
                return std::nullopt;
            auto world = MWBase::Environment::get().getWorld();
            auto* rendering = world->getRenderingManager();
            const auto hit = rendering->castCameraToViewportRay(
                .5f, .5f, 8192.f, true, false, true);
            const osg::Vec3d far = osg::Vec3d(0, 0, -8192)
                * osg::Matrixd::inverse(rendering->getSceneCamera().getViewMatrix());
            const osg::Vec3f point = hit.mHit ? hit.mHitPointWorld : osg::Vec3f(far);
            if (!std::isfinite(point.x()) || !std::isfinite(point.y()) || !std::isfinite(point.z()))
                return std::nullopt;
            auto capture = hit.mHit && !hit.mHitObject.isEmpty()
                ? captureMeleeAttack(hit.mHitObject, attackStrength, ESM::Weapon::AT_Chop) : std::nullopt;
            if (!capture)
                capture = MeleeAttackCapture{std::nullopt, combatSnapshot->serverTick(),
                    combatSnapshot->selfCombatRevision(), CombatRevision::initial(),
                    MeleeAttackType::Chop, attackStrength};
            capture->aimPoint = std::array{point.x(), point.y(), point.z()};
            return capture;
        }

        std::optional<MagicUseCapture> captureMagicUse(
            const ESM::RefId& spell, const MWWorld::Ptr& item, const MWWorld::Ptr& target) const
        {
            if (!mapping || !combatSnapshot)
                return std::nullopt;
            MagicUseCapture result;
            const auto& store = MWBase::Environment::get().getWorld()->getStore();
            if (!spell.empty())
            {
                const auto source = std::ranges::find_if(
                    mapping->spells, [&](const auto& value) { return refId(value.record) == spell; });
                if (source != mapping->spells.end())
                {
                    result.sourceKind = MagicUseSourceKind::Spell;
                    result.sourceId = source->id.value();
                }
                else if (mapping->manifest.openWorld() || !nativeItemRecords.empty())
                {
                    const auto* record = store.get<ESM::Spell>().search(spell);
                    if (!record || !record->mId.is<ESM::StringRefId>()
                        || (record->mData.mType != ESM::Spell::ST_Spell
                            && record->mData.mType != ESM::Spell::ST_Power))
                        return std::nullopt;
                    std::uint64_t hash = 14695981039346656037ull;
                    for (unsigned char c : record->mId.getRefIdString())
                    {
                        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                        if (c >= 128) return std::nullopt;
                        hash = (hash ^ c) * 1099511628211ull;
                    }
                    if (!hash) return std::nullopt;
                    result.sourceKind = MagicUseSourceKind::Spell;
                    result.sourceId = hash;
                }
                else
                    return std::nullopt;
            }
            else
            {
                const auto* source = item.isEmpty() ? nullptr : observedStack(item);
                if (!source || source->ground || source->container || !observedPlayerInventoryRevision)
                    return std::nullopt;
                result.sourceKind = MagicUseSourceKind::EnchantedItem;
                result.sourceId = source->stack.stackId.value();
            }
            result.sourceTick = combatSnapshot->serverTick();
            result.expectedCasterRevision = combatSnapshot->selfCombatRevision();
            result.expectedTargetRevision = combatSnapshot->selfCombatRevision();
            result.expectedInventoryRevision = observedPlayerInventoryRevision.value_or(InventoryRevision::initial());
            // A focus object does not turn a Self-only source into a targeted
            // cast. Preserve the same source semantics for spells and items.
            const auto source = spell.empty() ? item.getClass().getEnchantment(item) : spell;
            const auto* effects = magicVisualEffects(store, uint8_t(result.sourceKind), source.serializeText());
            const bool allowsFreeAim = effects && std::ranges::any_of(effects->mList, [](const auto& effect) {
                return effect.mData.mRange == ESM::RT_Target || effect.mData.mRange == ESM::RT_Self
                    || effect.mData.mRange == ESM::RT_Touch;
            });
            const auto freeAimFallback = [&]() -> std::optional<MagicUseCapture> {
                return allowsFreeAim ? std::optional<MagicUseCapture>(result) : std::nullopt;
            };
            if (effects && std::ranges::all_of(effects->mList,
                    [](const auto& effect) { return effect.mData.mRange == ESM::RT_Self; }))
                return result;
            if (target.isEmpty() || target == MWBase::Environment::get().getWorld()->getPlayerPtr())
                return result;

            if (target.getType() == ESM::Door::sRecordId)
            {
                for (const auto& [placement, door] : nativeDoors)
                {
                    const auto ref = MWWorld::localPlacedRef(placement,
                        MWBase::Environment::get().getWorld()->getContentFiles());
                    if (!ref || findActiveDoor(ref->mIndex, ref->mContentFile) != target) continue;
                    if (!door.contactRevision) return freeAimFallback();
                    result.targetKind = MagicUseTargetKind::Door;
                    result.targetId = placement;
                    result.expectedTargetRevision = CombatRevision::fromValue(door.contactRevision).value();
                    return result;
                }
                return freeAimFallback();
            }
            if (target.getType() == ESM::Container::sRecordId)
            {
                const auto id = containerId(target);
                const auto contact = id ? observedContainerContacts.find(*id) : observedContainerContacts.end();
                if (contact == observedContainerContacts.end()) return freeAimFallback();
                result.targetKind = MagicUseTargetKind::Container;
                result.targetId = id->value();
                result.expectedTargetRevision = CombatRevision::fromValue(contact->second).value();
                return result;
            }

            const auto actor = std::ranges::find_if(actorRemotes,
                [&](const auto& entry) { return entry.second.actor && entry.second.actor->ptr() == target; });
            std::optional<ActorId> actorId;
            if (actor != actorRemotes.end() && actor->second.lastObserved)
                actorId = actor->second.lastObserved->actorId();
            else
            {
                const auto native = std::ranges::find_if(nativeRemotes,
                    [&](const auto& entry) { return entry.second.actor && entry.second.actor->ptr() == target; });
                if (native != nativeRemotes.end()) actorId = ActorId::fromValue(native->first);
            }
            if (actorId)
            {
                const auto id = *actorId;
                const auto state
                    = std::ranges::lower_bound(combatSnapshot->actors(), id, {}, &ActorCombatSnapshot::actorId);
                if (state == combatSnapshot->actors().end() || state->actorId != id || state->dead)
                    return freeAimFallback();
                result.targetKind = MagicUseTargetKind::Actor;
                result.targetId = id.value();
                result.expectedTargetRevision = state->combatRevision;
                return result;
            }
            const auto player = std::ranges::find_if(
                remotes, [&](const auto& entry) { return entry.second.actor && entry.second.actor->ptr() == target; });
            if (player != remotes.end() && player->second.lastObserved)
            {
                const auto id = player->second.lastObserved->playerId();
                const auto state
                    = std::ranges::lower_bound(combatSnapshot->players(), id, {}, &PlayerCombatSnapshot::playerId);
                if (state == combatSnapshot->players().end() || state->playerId != id || state->dead)
                    return freeAimFallback();
                result.targetKind = MagicUseTargetKind::Player;
                result.targetId = id.value();
                result.expectedTargetRevision = state->combatRevision;
                return result;
            }
            return freeAimFallback();
        }

        std::optional<ObjectInteractionCapture> captureSecurityAttempt(
            const MWWorld::Ptr& target, const MWWorld::Ptr& tool, bool disarm) const
        {
            if (!mapping || !combatSnapshot || !observedPlayerInventoryRevision || target.isEmpty() || tool.isEmpty())
                return std::nullopt;
            const auto refNum = target.getCellRef().getRefNum();
            std::optional<InteractiveObjectId> objectId;
            if (mapping->manifest.openWorld())
            {
                if (const auto placed = MWWorld::placedRefId(refNum, MWBase::Environment::get().getWorld()->getContentFiles()))
                    objectId = InteractiveObjectId::fromValue(*placed);
            }
            for (const auto& candidate : mapping->interactiveObjects)
                if (!objectId && candidate.refNumIndex == refNum.mIndex
                    && (candidate.refNumContentFile == -1 || candidate.refNumContentFile == refNum.mContentFile))
                {
                    objectId = candidate.id;
                    break;
                }
            const auto observedObject = objectId ? observedDoors.find(*objectId) : observedDoors.end();
            const auto* observedTool = observedStack(tool);
            if (!objectId || observedObject == observedDoors.end() || !observedTool || observedTool->ground
                || observedTool->container)
                return std::nullopt;
            auto* cell = target.getCell();
            if (!cell)
                return std::nullopt;
            const auto canonicalCell = toCanonical(*cell->getCell(), *mapping);
            if (!canonicalCell)
                return std::nullopt;
            return ObjectInteractionCapture{ .objectId = *objectId,
                .targetCell = *canonicalCell,
                .interactionOrigin = playerOrigin(),
                .expectedRevision = observedObject->second.lastRevision,
                .kind = disarm ? ObjectInteractionKind::DisarmTrap : ObjectInteractionKind::PickLock,
                .requestedTool = observedTool->stack.stackId,
                .expectedInventoryRevision = *observedPlayerInventoryRevision,
                .expectedCombatRevision = combatSnapshot->selfCombatRevision() };
        }

        ProviderResult applyQuestJournal(
            const QuestJournalCatalog& catalog, const CanonicalPlayerQuestJournalState& state)
        {
            if (!mapping || mapping->manifest.id() != catalog.manifest()
                || mapping->quests.size() != catalog.quests().size())
                return ProviderResult::ContentMappingFailed;
            const auto questMapping = [&](QuestId id) -> const DesktopQuestMapping* {
                const auto found = std::ranges::lower_bound(mapping->quests, id, {}, &DesktopQuestMapping::id);
                return found == mapping->quests.end() || found->id != id ? nullptr : &*found;
            };
            const auto journalDeclaration = [&](JournalEntryId id) -> const JournalCatalogEntry* {
                const auto journal = catalog.journal();
                const auto found = std::ranges::find(journal, id, &JournalCatalogEntry::id);
                return found == journal.end() ? nullptr : &*found;
            };
            for (const auto& quest : catalog.quests())
                if (!questMapping(quest.id))
                    return ProviderResult::ContentMappingFailed;
            for (const auto& quest : state.quests)
                if (!questMapping(quest.id) || quest.stage.value() > std::numeric_limits<int>::max())
                    return ProviderResult::ContentMappingFailed;
            for (const auto& entry : state.journal)
            {
                const auto* declaration = journalDeclaration(entry.id);
                if (!declaration || !questMapping(declaration->quest)
                    || declaration->stage.value() > std::numeric_limits<int>::max())
                    return ProviderResult::ContentMappingFailed;
            }
            for (const auto& quest : catalog.quests())
                if (quest.initialStage.value() > std::numeric_limits<int>::max())
                    return ProviderResult::ContentMappingFailed;

            auto world = MWBase::Environment::get().getWorld();
            if (!world)
                return ProviderResult::PresentationFailed;
            auto journal = MWBase::Environment::get().getJournal();
            journal->clear();
            const auto player = world->getPlayerPtr();
            for (const auto& entry : state.journal)
            {
                const auto* declaration = journalDeclaration(entry.id);
                const auto* local = questMapping(declaration->quest);
                journal->addEntry(refId(local->record), static_cast<int>(declaration->stage.value()), player);
            }
            for (const auto& quest : catalog.quests())
            {
                const auto current = std::ranges::find(state.quests, quest.id, &CanonicalQuestState::id);
                const auto stage = current == state.quests.end() ? quest.initialStage : current->stage;
                journal->setJournalIndex(refId(questMapping(quest.id)->record), static_cast<int>(stage.value()));
            }
            return ProviderResult::Accepted;
        }

        ProviderResult applyWeather(std::span<const WeatherRegionSnapshot> regions, ServerTick serverTick)
        {
            if (!mapping || regions.empty())
                return ProviderResult::ContentMappingFailed;
            struct Mapped
            {
                ESM::RefId region;
                ESM::RefId current;
                ESM::RefId target;
                float transitionFactor;
                float transitionDelta;
            };
            std::vector<Mapped> mapped;
            mapped.reserve(regions.size());
            auto world = MWBase::Environment::get().getWorld();
            auto store = MWBase::Environment::get().getESMStore();
            if (!world)
                return ProviderResult::PresentationFailed;
            std::vector<DesktopWeatherRegionMapping> nativeRegions;
            std::vector<DesktopWeatherMapping> nativeWeather;
            const bool native = (regions.front().region.value() & 0xc000000000000000ull) == 0xc000000000000000ull;
            if (native)
            {
                for (const auto& region : store->get<ESM::Region>())
                {
                    if (nativeRegions.size() == MaximumWeatherRegions) return ProviderResult::ContentMappingFailed;
                    nativeRegions.push_back({*WeatherRegionId::fromValue(MWWorld::environmentRecordId(region.mId)),
                        std::string(region.mId.getRefIdString())});
                }
                for (const auto name : MWWorld::WeatherNames)
                    nativeWeather.push_back({*WeatherId::fromValue(MWWorld::environmentRecordId(ESM::RefId::stringRefId(name))),
                        std::string(name)});
                std::ranges::sort(nativeRegions, {}, &DesktopWeatherRegionMapping::id);
                std::ranges::sort(nativeWeather, {}, &DesktopWeatherMapping::id);
                for (size_t i = 1; i < nativeRegions.size(); ++i)
                    if (nativeRegions[i - 1].id == nativeRegions[i].id) return ProviderResult::ContentMappingFailed;
            }
            const auto& regionMappings = native ? nativeRegions : mapping->weatherRegions;
            const auto& weatherMappings = native ? nativeWeather : mapping->weather;
            if (regionMappings.size() != regions.size()) return ProviderResult::ContentMappingFailed;
            for (const auto& state : regions)
            {
                const auto region = std::ranges::lower_bound(
                    regionMappings, state.region, {}, &DesktopWeatherRegionMapping::id);
                const auto current
                    = std::ranges::lower_bound(weatherMappings, state.currentWeather, {}, &DesktopWeatherMapping::id);
                const auto target
                    = std::ranges::lower_bound(weatherMappings, state.targetWeather, {}, &DesktopWeatherMapping::id);
                if (region == regionMappings.end() || region->id != state.region
                    || current == weatherMappings.end() || current->id != state.currentWeather
                    || target == weatherMappings.end() || target->id != state.targetWeather)
                    return ProviderResult::ContentMappingFailed;
                const auto localRegion = refId(region->record);
                const auto localCurrent = refId(current->record);
                const auto localTarget = refId(target->record);
                if (!store->get<ESM::Region>().search(localRegion) || !world->getWeather(localCurrent)
                    || !world->getWeather(localTarget))
                    return ProviderResult::ContentMappingFailed;
                float factor = 1.f;
                float delta = 0.f;
                if (state.currentWeather != state.targetWeather && state.transitionEndTick > state.transitionStartTick
                    && serverTick < state.transitionEndTick)
                {
                    delta = static_cast<float>(ServerTicksPerSecond)
                        / static_cast<float>(state.transitionEndTick.value() - state.transitionStartTick.value());
                    if (serverTick <= state.transitionStartTick)
                        factor = 0.f;
                    else
                    {
                        const double elapsed
                            = static_cast<double>(serverTick.value() - state.transitionStartTick.value());
                        const double duration
                            = static_cast<double>(state.transitionEndTick.value() - state.transitionStartTick.value());
                        factor = static_cast<float>(elapsed / duration);
                    }
                }
                mapped.push_back({ localRegion, localCurrent, localTarget, factor, delta });
            }
            world->setWeatherAuthority(true);
            for (const auto& state : mapped)
                if (!world->applyAuthoritativeWeather(
                        state.region, state.current, state.target, state.transitionFactor, state.transitionDelta))
                    return ProviderResult::PresentationFailed;
            return ProviderResult::Accepted;
        }

        ProviderResult applyWorldTime(const ReliableWorldTimeState& state)
        {
            auto world = MWBase::Environment::get().getWorld();
            if (!world)
                return ProviderResult::PresentationFailed;
            world->setWorldTimeAuthority(true);
            const auto& time = state.time;
            return world->applyAuthoritativeWorldTime(
                       time.day, time.month, time.year, time.millisecondsSinceMidnight, time.timeScaleUnits, time.daysPassed)
                ? ProviderResult::Accepted
                : ProviderResult::PresentationFailed;
        }

        ProviderResult applyNativeActorCombat(MWRender::ReplicatedActor& actor, const ActorCombatSnapshot& combat)
        {
            auto ptr = actor.ptr();
            auto& stats = ptr.getClass().getCreatureStats(ptr);
            if (!combat.dead && stats.isDead()) stats.resurrect();
            auto health = stats.getHealth();
            health.setBase(combat.maximumHealth);
            health.setCurrent(combat.health);
            stats.setHealth(health);
            auto fatigue = stats.getFatigue();
            fatigue.setBase(combat.maximumFatigue);
            fatigue.setCurrent(combat.fatigue, true, true);
            stats.setFatigue(fatigue);
            auto magicka = stats.getMagicka();
            magicka.setBase(combat.maximumMagicka);
            magicka.setCurrent(combat.magicka, true, true);
            stats.setMagicka(magicka);
            if (combat.knockout.state) stats.setKnockedDown(combat.knockout.state >= 2);
            setParalyzed(stats, combat.knockout.paralyzed);
            if ((actorTimeline.empty() && !replicatedActorResultAccepted(actor.setKnockout(combat.knockout.state, combat.knockout.frame)))
                || (actorTimeline.empty() && !replicatedActorResultAccepted(actor.setCast(combat.castPhase >= 3 && !combat.dead,
                    combat.castRange, combat.castStop ? float(combat.castElapsed) / combat.castStop : 0.f)))
                || !replicatedActorResultAccepted(actor.setDead(combat.dead)))
                return ProviderResult::PresentationFailed;
            return ProviderResult::Accepted;
        }

        ProviderResult applyRemotePlayerCombat(MWRender::ReplicatedActor& actor,
            PlayerId playerId, const LatestWinsCombatSnapshot& snapshot)
        {
            const auto combat = std::ranges::lower_bound(snapshot.players(), playerId, {}, &PlayerCombatSnapshot::playerId);
            if (combat == snapshot.players().end() || combat->playerId != playerId)
                return ProviderResult::Accepted;
            if (actorTimeline.empty()) for (const auto& swing : snapshot.swings())
                if (swing.playerId == playerId
                    && !replicatedActorResultAccepted(actor.setMelee(swing.group,
                        swing.interruption || combat->dead ? 0 : swing.phase,
                        swing.direction, swing.strength, swing.completion)))
                    return ProviderResult::PresentationFailed;
            auto ptr = actor.ptr();
            auto& stats = ptr.getClass().getCreatureStats(ptr);
            if (!combat->dead && stats.isDead()) stats.resurrect();
            auto health = stats.getHealth();
            health.setBase(combat->maximumHealth);
            health.setCurrent(combat->health);
            stats.setHealth(health);
            auto fatigue = stats.getFatigue();
            fatigue.setBase(combat->maximumFatigue);
            fatigue.setCurrent(combat->fatigue, true, true);
            stats.setFatigue(fatigue);
            auto magicka = stats.getMagicka();
            magicka.setBase(combat->maximumMagicka);
            magicka.setCurrent(combat->magicka, true, true);
            stats.setMagicka(magicka);
            if (combat->knockout.state) stats.setKnockedDown(combat->knockout.state >= 2);
            setParalyzed(stats, combat->knockout.paralyzed);
            if ((actorTimeline.empty() && !replicatedActorResultAccepted(actor.setKnockout(combat->knockout.state, combat->knockout.frame)))
                || !replicatedActorResultAccepted(actor.setDead(combat->dead)))
                return ProviderResult::PresentationFailed;
            return ProviderResult::Accepted;
        }

        ProviderResult applyCombat(
            const LatestWinsCombatSnapshot& snapshot, std::span<const ReliableCombatEventBatch> events)
        {
            if (combatSnapshot && (snapshot.serverTick() < combatSnapshot->serverTick()
                || snapshot.canonicalRevision() < combatSnapshot->canonicalRevision()))
                return ProviderResult::Accepted;
            if (combatSnapshot && snapshot.serverTick() == combatSnapshot->serverTick()
                && snapshot.canonicalRevision() == combatSnapshot->canonicalRevision() && snapshot != *combatSnapshot)
            {
                Log(Debug::Error) << "TES3MP combat presentation: conflicting snapshot at the same tick";
                return ProviderResult::PresentationFailed;
            }
            actorTimeline.observe(snapshot);
            auto world = MWBase::Environment::get().getWorld();
            if (!world)
                return ProviderResult::PresentationFailed;
            auto player = world->getPlayerPtr();
            auto& playerStats = player.getClass().getCreatureStats(player);
            const bool wasDead = playerStats.isDead();
            if (actorTimeline.empty()) for (const auto& swing : snapshot.swings())
            {
                const unsigned phase = swing.interruption ? 0 : swing.phase;
                if (swing.playerId == snapshot.selfPlayerId())
                {
                    auto* animation = world->getAnimation(player);
                    if (!animation || !animation->setCommittedMelee(swing.group,
                            snapshot.selfDead() ? 0 : phase, swing.direction, swing.strength, swing.completion))
                        return ProviderResult::PresentationFailed;
                    animation->showWeapons(phase >= 1 && phase <= 3 && !snapshot.selfDead()
                        ? swing.source != 0 : playerStats.getDrawState() == MWMechanics::DrawState::Weapon);
                }
            }
            const auto knockout = snapshot.selfKnockout();
            auto* animation = world->getAnimation(player);
            if (actorTimeline.empty() && (!animation || !animation->setCommittedKnockout(knockout.state, knockout.frame)))
                return ProviderResult::PresentationFailed;
            if (knockout.state) playerStats.setKnockedDown(knockout.state >= 2);
            setParalyzed(playerStats, knockout.paralyzed);
            auto sound = MWBase::Environment::get().getSoundManager();
            if (!snapshot.selfDead() && playerStats.isDead())
                MWBase::Environment::get().getMechanicsManager()->resurrect(player);
            auto playerHealth = playerStats.getHealth();
            playerHealth.setBase(snapshot.selfMaximumHealth());
            playerHealth.setCurrent(snapshot.selfHealth());
            playerStats.setHealth(playerHealth);
            if (const auto* coordinator = MWBase::Environment::get().getMultiplayerCoordinator();
                coordinator && coordinator->ownsPlayerLives())
            {
                const auto windows = MWBase::Environment::get().getWindowManager();
                if (snapshot.selfDead() && !windows->containsMode(MWGui::GM_MainMenu))
                    windows->pushGuiMode(MWGui::GM_MainMenu);
                else if (!snapshot.selfDead() && wasDead)
                    windows->removeGuiMode(MWGui::GM_MainMenu);
            }
            auto fatigue = playerStats.getFatigue();
            fatigue.setBase(snapshot.selfMaximumFatigue());
            fatigue.setCurrent(snapshot.selfFatigue(), true, true);
            playerStats.setFatigue(fatigue);
            auto magicka = playerStats.getMagicka();
            magicka.setBase(snapshot.selfMaximumMagicka());
            magicka.setCurrent(snapshot.selfMagicka(), true, true);
            playerStats.setMagicka(magicka);
            const std::array skillIds{ ESM::Skill::Block, ESM::Skill::ShortBlade, ESM::Skill::LongBlade,
                ESM::Skill::BluntWeapon, ESM::Skill::Axe, ESM::Skill::Spear, ESM::Skill::HandToHand,
                ESM::Skill::LightArmor, ESM::Skill::MediumArmor, ESM::Skill::HeavyArmor, ESM::Skill::Unarmored,
                ESM::Skill::Security, ESM::Skill::Alteration, ESM::Skill::Conjuration, ESM::Skill::Destruction,
                ESM::Skill::Illusion, ESM::Skill::Mysticism, ESM::Skill::Restoration, ESM::Skill::Enchant };
            auto& npcStats = player.getClass().getNpcStats(player);
            const auto* playerNpc = player.get<ESM::NPC>()->mBase;
            const auto* playerClass = playerNpc && !playerNpc->mClass.empty()
                ? world->getStore().get<ESM::Class>().search(playerNpc->mClass) : nullptr;
            for (const auto& confirmed : snapshot.selfSkills())
            {
                const auto index = static_cast<std::size_t>(confirmed.skill);
                if (index >= skillIds.size())
                    return ProviderResult::PresentationFailed;
                auto skill = npcStats.getSkill(skillIds[index]);
                skill.setBase(confirmed.value);
                npcStats.setSkill(skillIds[index], skill);
                float progress = confirmed.progress;
                if (playerClass)
                    progress *= npcStats.getSkillProgressRequirement(skillIds[index], *playerClass);
                skill.setProgress(progress);
                npcStats.setSkill(skillIds[index], skill);
            }

            for (auto& [entity, remote] : actorRemotes)
            {
                (void)entity;
                if (!remote.actor || !remote.lastObserved)
                    continue;
                const auto combat = std::ranges::lower_bound(
                    snapshot.actors(), remote.lastObserved->actorId(), {}, &ActorCombatSnapshot::actorId);
                if (combat == snapshot.actors().end() || combat->actorId != remote.lastObserved->actorId())
                    continue;
                auto& stats = remote.actor->ptr().getClass().getCreatureStats(remote.actor->ptr());
                if (!combat->dead && stats.isDead())
                    stats.resurrect();
                auto health = stats.getHealth();
                health.setBase(combat->maximumHealth);
                health.setCurrent(combat->health);
                stats.setHealth(health);
                auto actorFatigue = stats.getFatigue();
                actorFatigue.setBase(combat->maximumFatigue);
                actorFatigue.setCurrent(combat->fatigue, true, true);
                stats.setFatigue(actorFatigue);
                auto actorMagicka = stats.getMagicka();
                actorMagicka.setBase(combat->maximumMagicka);
                actorMagicka.setCurrent(combat->magicka, true, true);
                stats.setMagicka(actorMagicka);
                if (combat->knockout.state) stats.setKnockedDown(combat->knockout.state >= 2);
                setParalyzed(stats, combat->knockout.paralyzed);
                if (actorTimeline.empty() && !replicatedActorResultAccepted(remote.actor->setKnockout(
                        combat->knockout.state, combat->knockout.frame)))
                    return ProviderResult::PresentationFailed;
                if (actorTimeline.empty() && !replicatedActorResultAccepted(remote.actor->setCast(combat->castPhase >= 3 && !combat->dead,
                        combat->castRange, combat->castStop ? float(combat->castElapsed) / combat->castStop : 0.f)))
                    return ProviderResult::PresentationFailed;
                const auto deathResult = remote.actor->setDead(combat->dead);
                if (!replicatedActorResultAccepted(deathResult))
                {
                    Log(Debug::Error) << "TES3MP combat actor death presentation: "
                                      << replicatedActorResultName(deathResult);
                    return ProviderResult::PresentationFailed;
                }
            }
            for (auto& [placement, remote] : nativeRemotes)
            {
                if (!remote.actor) continue;
                const auto actorId = ActorId::fromValue(placement);
                if (!actorId) return ProviderResult::PresentationFailed;
                const auto combat = std::ranges::lower_bound(
                    snapshot.actors(), *actorId, {}, &ActorCombatSnapshot::actorId);
                if (combat == snapshot.actors().end() || combat->actorId != *actorId) continue;
                if (applyNativeActorCombat(*remote.actor, *combat) != ProviderResult::Accepted)
                    return ProviderResult::PresentationFailed;
            }
            for (auto& [entity, remote] : remotes)
            {
                (void)entity;
                if (!remote.actor || !remote.lastObserved)
                    continue;
                if (applyRemotePlayerCombat(*remote.actor, remote.lastObserved->playerId(), snapshot)
                    != ProviderResult::Accepted)
                    return ProviderResult::PresentationFailed;
            }
            const auto meleeActor = [&](ActorId id) -> MWRender::ReplicatedActor* {
                if (const auto native = nativeRemotes.find(id.value()); native != nativeRemotes.end())
                    return native->second.actor.get();
                const auto remote = std::ranges::find_if(actorRemotes, [&](const auto& entry) {
                    return entry.second.actor && entry.second.lastObserved
                        && entry.second.lastObserved->actorId() == id;
                });
                return remote == actorRemotes.end() ? nullptr : remote->second.actor.get();
            };
            const auto peerReplica = [&](PlayerId id) -> MWRender::ReplicatedActor* {
                const auto found = std::ranges::find_if(remotes, [&](const auto& entry) {
                    return entry.second.actor && entry.second.lastObserved
                        && entry.second.lastObserved->playerId() == id;
                });
                return found == remotes.end() ? nullptr : found->second.actor.get();
            };
            const auto applySelfMeleeDefense = [&](bool blocked, float damage, MeleeDamageStat damagedStat) {
                if (blocked)
                {
                    playerStats.setBlock(true);
                    auto& inventory = player.getClass().getInventoryStore(player);
                    const auto shield = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
                    if (shield != inventory.end())
                    {
                        const auto skill = shield->getClass().getEquipmentSkill(*shield);
                        const auto soundId = skill == ESM::Skill::LightArmor
                            ? ESM::RefId::stringRefId("Light Armor Hit")
                            : skill == ESM::Skill::MediumArmor ? ESM::RefId::stringRefId("Medium Armor Hit")
                                                               : ESM::RefId::stringRefId("Heavy Armor Hit");
                        sound->playSound3D(player, soundId, 1.f, 1.f);
                    }
                    else
                        sound->playSound3D(player, ESM::RefId::stringRefId("Light Armor Hit"), 1.f, 1.f);
                }
                else if (damage > 0.f)
                {
                    if (actorTimeline.empty()) playerStats.setHitRecovery(true);
                    const auto soundId = damagedStat == MeleeDamageStat::Fatigue
                        ? ESM::RefId::stringRefId("Hand To Hand Hit")
                        : ESM::RefId::stringRefId("Health Damage");
                    sound->playSound3D(player, soundId, 1.f, 1.f);
                    if (damagedStat == MeleeDamageStat::Health)
                        MWBase::Environment::get().getWindowManager()->activateHitOverlay();
                }
            };
            for (const auto& batch : events)
            {
                for (const auto& event : batch.events())
                {
                    if (!event.hit)
                        continue;
                    auto* actor = meleeActor(event.targetActorId);
                    if (event.blocked)
                    {
                        if (actor)
                            (void)actor->playBlock();
                    }
                    else
                    {
                        if (actorTimeline.empty() && actor && !replicatedActorResultAccepted(actor->playAction(MWRender::ReplicatedActorAction::Hit)))
                            return ProviderResult::PresentationFailed;
                        if (actor && event.damage > 0.f)
                        {
                            const auto soundId = event.damagedStat == MeleeDamageStat::Fatigue
                                ? ESM::RefId::stringRefId("Hand To Hand Hit")
                                : ESM::RefId::stringRefId("Health Damage");
                            sound->playSound3D(actor->ptr(), soundId, 1.f, 1.f);
                            if (event.attackerPlayerId == snapshot.selfPlayerId())
                                MWBase::Environment::get().getWindowManager()->setEnemy(actor->ptr());
                        }
                    }
                }
                for (const auto& event : batch.actorEvents())
                {
                    auto* actor = meleeActor(event.attackerActorId);
                    if (actorTimeline.empty() && actor && !replicatedActorResultAccepted(actor->playAction(MWRender::ReplicatedActorAction::Attack)))
                        return ProviderResult::PresentationFailed;
                    if (event.targetPlayerId == snapshot.selfPlayerId() && event.hit)
                        applySelfMeleeDefense(event.blocked, event.damage, event.damagedStat);
                    else if (event.hit)
                    {
                        if (auto* peer = peerReplica(event.targetPlayerId))
                        {
                            if (event.blocked)
                                (void)peer->playBlock();
                            else if (event.damage > 0.f)
                            {
                                if (actorTimeline.empty())
                                    (void)peer->playAction(MWRender::ReplicatedActorAction::Hit);
                                const auto soundId = event.damagedStat == MeleeDamageStat::Fatigue
                                    ? ESM::RefId::stringRefId("Hand To Hand Hit")
                                    : ESM::RefId::stringRefId("Health Damage");
                                sound->playSound3D(peer->ptr(), soundId, 1.f, 1.f);
                            }
                        }
                    }
                }
                for (const auto& event : batch.playerEvents())
                {
                    if (!event.hit)
                        continue;
                    if (event.targetPlayerId == snapshot.selfPlayerId())
                        applySelfMeleeDefense(event.blocked, event.damage, event.damagedStat);
                    else if (auto* peer = peerReplica(event.targetPlayerId))
                    {
                        if (event.blocked)
                            (void)peer->playBlock();
                        else if (event.damage > 0.f)
                        {
                            if (actorTimeline.empty())
                                (void)peer->playAction(MWRender::ReplicatedActorAction::Hit);
                            const auto soundId = event.damagedStat == MeleeDamageStat::Fatigue
                                ? ESM::RefId::stringRefId("Hand To Hand Hit")
                                : ESM::RefId::stringRefId("Health Damage");
                            sound->playSound3D(peer->ptr(), soundId, 1.f, 1.f);
                            if (event.attackerPlayerId == snapshot.selfPlayerId())
                                MWBase::Environment::get().getWindowManager()->setEnemy(peer->ptr());
                        }
                    }
                }
                for (const auto& event : batch.magicEvents())
                {
                    if (!event.castSucceeded)
                        continue;
                    if (event.targetKind == MagicUseTargetKind::Actor && event.targetHealthDelta < 0.f)
                    {
                        const auto target = ActorId::fromValue(event.targetId);
                        auto* actor = target ? meleeActor(*target) : nullptr;
                        if (actor && !event.actorCaster() && event.casterId() == snapshot.selfPlayerId().value())
                            MWBase::Environment::get().getWindowManager()->setEnemy(actor->ptr());
                        if (actorTimeline.empty() && actor
                            && !replicatedActorResultAccepted(actor->playAction(MWRender::ReplicatedActorAction::Hit)))
                            return ProviderResult::PresentationFailed;
                    }
                    if (event.targetKind == MagicUseTargetKind::Player && event.targetHealthDelta < 0.f)
                    {
                        const auto target = PlayerId::fromValue(event.targetId);
                        if (target && *target == snapshot.selfPlayerId())
                        {
                            if (actorTimeline.empty()) playerStats.setHitRecovery(true);
                            MWBase::Environment::get().getWindowManager()->activateHitOverlay();
                        }
                        const auto remote = target ? std::ranges::find_if(remotes,
                                                         [&](const auto& entry) {
                                                             return entry.second.actor && entry.second.lastObserved
                                                                 && entry.second.lastObserved->playerId() == *target;
                                                         })
                                                   : remotes.end();
                        if (actorTimeline.empty() && remote != remotes.end()
                            && !replicatedActorResultAccepted(
                                remote->second.actor->playAction(MWRender::ReplicatedActorAction::Hit)))
                        return ProviderResult::PresentationFailed;
                    }
                }
                for (const auto& event : batch.magicEffectEvents())
                {
                    if (event.eventKind == MagicEffectCombatEventKind::Ended)
                        activeMagicEffects.erase(event.instanceId);
                    if (event.appliedDelta >= 0.f)
                        continue;
                    if (event.targetKind == MagicUseTargetKind::Actor)
                    {
                        const auto target = ActorId::fromValue(event.targetId);
                        auto* actor = target ? meleeActor(*target) : nullptr;
                        if (actorTimeline.empty() && actor
                            && !replicatedActorResultAccepted(actor->playAction(MWRender::ReplicatedActorAction::Hit)))
                            return ProviderResult::PresentationFailed;
                    }
                    else if (event.targetKind == MagicUseTargetKind::Player)
                    {
                        const auto target = PlayerId::fromValue(event.targetId);
                        if (target && *target == snapshot.selfPlayerId()
                            && event.effectKind <= DirectMagicEffectKind::DamageHealth)
                        {
                            if (actorTimeline.empty()) playerStats.setHitRecovery(true);
                            MWBase::Environment::get().getWindowManager()->activateHitOverlay();
                        }
                        const auto remote = target ? std::ranges::find_if(remotes,
                                                         [&](const auto& entry) {
                                                             return entry.second.actor && entry.second.lastObserved
                                                                 && entry.second.lastObserved->playerId() == *target;
                                                         })
                                                   : remotes.end();
                        if (actorTimeline.empty() && remote != remotes.end()
                            && !replicatedActorResultAccepted(
                                remote->second.actor->playAction(MWRender::ReplicatedActorAction::Hit)))
                            return ProviderResult::PresentationFailed;
                    }
                }
                combatSnapshot = snapshot;
                for (const auto& cue : batch.magicImpactCues())
                {
                    // Stock collects reflected ordinals into one reflected spell and
                    // attaches its protection VFX once. Absorption remains per effect.
                    if (cue.presentation == 1 && cue.outcome == 2)
                    {
                        ReflectionKey key{cue.targetKind, cue.target, cue.targetLife, cue.casterKind,
                            cue.caster, cue.casterLife, cue.command, cue.record};
                        if (std::ranges::find(presentedReflections, key) != presentedReflections.end()) continue;
                        if (presentedReflections.size() == MaximumReplicatedMagicImpactCues)
                            presentedReflections.erase(presentedReflections.begin());
                        presentedReflections.push_back(std::move(key));
                    }
                    if (cue.range == 3 && cue.presentation != 2 && cue.casterKind == 1
                        && cue.caster == snapshot.selfPlayerId().value() && predictedMagicSource
                        && ESM::RefId::stringRefId(*predictedMagicSource) == ESM::RefId::stringRefId(cue.record))
                    {
                        predictedMagicSource.reset();
                        continue;
                    }
                    const auto target = cue.presentation == 1
                        ? magicTarget(cue.targetKind, cue.target, cue.targetLife)
                        : magicTarget(cue.casterKind, cue.caster, cue.casterLife);
                    if (!presentMagicImpact(*world, cue, target)) return ProviderResult::PresentationFailed;
                }
            }
            std::map<ActiveMagicEffectId, ActiveMagicEffectSnapshot> confirmedEffects;
            for (const auto& effect : snapshot.activeEffects())
                if (!confirmedEffects.emplace(effect.instanceId, effect).second)
                    return ProviderResult::PresentationFailed;
            activeMagicEffects = std::move(confirmedEffects);
            combatSnapshot = snapshot;
            return ProviderResult::Accepted;
        }

        MWWorld::Ptr magicTarget(uint8_t kind, uint64_t id, uint64_t life) const
        {
            auto world = MWBase::Environment::get().getWorld();
            if (kind <= 2)
            {
                if (!combatSnapshot || std::ranges::none_of(combatSnapshot->presentation(), [&](const auto& pose) {
                        return pose.kind == kind && pose.id == id && pose.life == life;
                    })) return {};
                if (kind == 1 && id == combatSnapshot->selfPlayerId().value()) return world->getPlayerPtr();
                if (kind == 1)
                    for (const auto& [entity, remote] : remotes)
                        if (remote.actor && remote.lastObserved && remote.lastObserved->playerId().value() == id)
                            return remote.actor->ptr();
                if (kind == 2)
                {
                    if (const auto found = nativeRemotes.find(id); found != nativeRemotes.end() && found->second.actor)
                        return found->second.actor->ptr();
                    for (const auto& [entity, remote] : actorRemotes)
                        if (remote.actor && remote.lastObserved && remote.lastObserved->actorId().value() == id)
                            return remote.actor->ptr();
                }
                return {};
            }
            const auto ref = MWWorld::localPlacedRef(id, world->getContentFiles());
            if (!ref) return {};
            return kind == 3 ? findActiveDoor(ref->mIndex, ref->mContentFile)
                             : findActiveContainer(ref->mIndex, ref->mContentFile);
        }

        ProviderResult advance(MonotonicInstant now)
        {
            actorTimeline.advance(now);
            poseEvidence.clear();
            projectileEvidence.clear();
            magicProjectileEvidence.clear();
            const auto presentationTick = actorTimeline.empty() ? std::optional<double>{} : actorTimeline.tick();
            auto world = MWBase::Environment::get().getWorld();
            if (world)
            {
                auto* rendering = world->getRenderingManager();
                auto flights = actorTimeline.sampleProjectiles();
                const auto cues = actorTimeline.sampleTerminalCues();
                flights.insert(flights.end(), cues.begin(), cues.end());
                std::set<std::tuple<uint8_t, uint64_t, uint64_t, uint64_t>> desired;
                for (const auto& flight : flights)
                {
                    const auto key = std::tuple(flight.casterKind, flight.caster, flight.casterLife, flight.command);
                    desired.insert(key);
                    const std::string effect = "tes3mp-projectile/" + std::to_string(flight.casterKind) + '/'
                        + std::to_string(flight.caster) + '/' + std::to_string(flight.casterLife) + '/'
                        + std::to_string(flight.command);
                    const osg::Vec3f position(flight.position[0], flight.position[1], flight.position[2]);
                    osg::Quat attitude;
                    const osg::Vec3f velocity(flight.velocity[0], flight.velocity[1], flight.velocity[2]);
                    if (velocity.length2() > 0) attitude.makeRotate(osg::Vec3f(0, 1, 0), velocity);
                    if (!rendering->moveEffect(effect, position, attitude))
                    {
                        const auto id = ESM::RefId::stringRefId(flight.record);
                        const auto* weapon = world->getStore().get<ESM::Weapon>().search(id);
                        if (!weapon || weapon->mModel.empty())
                            continue;
                        const auto model = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(weapon->mModel));
                        rendering->spawnEffect(model, {}, position, 1.f, false, false, effect, true);
                        if (!rendering->moveEffect(effect, position, attitude))
                            return ProviderResult::PresentationFailed;
                    }
                    renderedProjectiles[key] = effect;
                    projectileEvidence.push_back({flight, presentationTick.value_or(0)});
                }
                for (auto it = renderedProjectiles.begin(); it != renderedProjectiles.end();)
                    if (!desired.contains(it->first))
                    {
                        rendering->removeEffect(it->second);
                        it = renderedProjectiles.erase(it);
                    }
                    else ++it;
                std::set<std::tuple<uint8_t, uint64_t, uint64_t, uint64_t>> desiredMagic;
                for (const auto& flight : actorTimeline.sampleMagicProjectiles())
                {
                    const auto key = std::tuple(flight.casterKind, flight.caster, flight.casterLife, flight.command);
                    desiredMagic.insert(key);
                    const std::string effect = "tes3mp-magic/" + std::to_string(flight.casterKind) + '/'
                        + std::to_string(flight.caster) + '/' + std::to_string(flight.casterLife) + '/'
                        + std::to_string(flight.command);
                    const osg::Vec3f position(flight.position[0], flight.position[1], flight.position[2]);
                    const osg::Vec3f velocity(flight.velocity[0], flight.velocity[1], flight.velocity[2]);
                    osg::Quat attitude;
                    if (velocity.length2() > 0) attitude.makeRotate(osg::Vec3f(0, 1, 0), velocity);
                    if (!rendering->moveEffect(effect, position, attitude))
                    {
                        if (auto found = magicBoltSounds.find(key); found != magicBoltSounds.end())
                        {
                            auto sounds = MWBase::Environment::get().getSoundManager();
                            for (auto* sound : found->second) sounds->stopSound(sound);
                            magicBoltSounds.erase(found);
                        }
                        const auto visual = magicBoltVisual(world->getStore(), flight.sourceKind, flight.record);
                        if (!visual) return ProviderResult::PresentationFailed;
                        rendering->spawnMagicBolt(visual->models, visual->particle, position,
                            visual->lightColor, effect);
                        magicBoltAppearance[key] = {visual->models.size(), visual->lightColor};
                        if (!rendering->moveEffect(effect, position, attitude))
                            return ProviderResult::PresentationFailed;
                        auto sounds = MWBase::Environment::get().getSoundManager();
                        for (const auto& id : visual->sounds)
                            if (auto* sound = sounds->playSound3D(position, id, 1.f, 1.f,
                                    MWSound::Type::Sfx, MWSound::PlayMode::Loop))
                                magicBoltSounds[key].push_back(sound);
                    }
                    for (auto* sound : magicBoltSounds[key])
                    {
                        sound->setPosition(position);
                        sound->setVelocity(velocity);
                    }
                    renderedMagicProjectiles[key] = effect;
                    const auto appearance = magicBoltAppearance.find(key);
                    if (appearance == magicBoltAppearance.end()) return ProviderResult::PresentationFailed;
                    magicProjectileEvidence.push_back({flight, presentationTick.value_or(0),
                        magicBoltSounds[key].size(), appearance->second.first, appearance->second.second});
                }
                for (auto it = renderedMagicProjectiles.begin(); it != renderedMagicProjectiles.end();)
                    if (!desiredMagic.contains(it->first))
                    {
                        rendering->removeEffect(it->second);
                        if (auto found = magicBoltSounds.find(it->first); found != magicBoltSounds.end())
                        {
                            auto sounds = MWBase::Environment::get().getSoundManager();
                            for (auto* sound : found->second) sounds->stopSound(sound);
                            magicBoltSounds.erase(found);
                        }
                        magicBoltAppearance.erase(it->first);
                        it = renderedMagicProjectiles.erase(it);
                    }
                    else ++it;
            }
            if (world->getPlayer().takeLocalMouseMeleeSubmitted())
            {
                localMouseMeleeAwaitingServer = true;
                localMouseMeleeSubmittedAt = now;
            }
            if (!actorTimeline.empty() && combatSnapshot)
            {
                const auto apply = [&](const MWWorld::Ptr& ptr, MWRender::Animation* animation,
                    MWRender::ReplicatedActor* replica, uint8_t kind, uint64_t id) {
                    const auto pose = actorTimeline.sample(kind, id);
                    if (!pose || ptr.isEmpty()) return true;
                    if (!animation) return false;
                    const auto& p = *pose;
                    const bool dead = p.dead;
                    if (!dead)
                        for (const auto group : MWMechanics::DeathAnimationGroups)
                            if (animation->getInfo(group))
                                animation->disable(group);
                    unsigned deathGroup = 0;
                    if (dead)
                    {
                        const auto found = std::ranges::find(MWMechanics::DeathAnimationGroups, p.group);
                        if (found != MWMechanics::DeathAnimationGroups.end())
                            deathGroup = unsigned(found - MWMechanics::DeathAnimationGroups.begin()) + 1;
                        if (ptr == world->getPlayerPtr() && animation->committedBodyState() != 5)
                        {
                            world->useDeathCamera();
                            animation = world->getAnimation(ptr);
                            if (!animation) return false;
                        }
                    }
                    const bool casting = !dead && p.bodyState == 1 && p.castPhase >= 3;
                    bool skipSelfMelee = false;
                    if (replica == nullptr)
                    {
                        if (localMouseMeleeAwaitingServer)
                        {
                            if (p.action != 0 && p.action != lastSelfMeleeAction && p.phase >= 1 && p.phase <= 3)
                            {
                                localPredictedMeleeAction = p.action;
                                localMouseMeleeAwaitingServer = false;
                            }
                            else if (localMouseMeleeSubmittedAt
                                && now.nanoseconds() >= localMouseMeleeSubmittedAt->nanoseconds()
                                && now.nanoseconds() - localMouseMeleeSubmittedAt->nanoseconds() > 500'000'000)
                                localMouseMeleeAwaitingServer = false;
                        }
                        if (p.action != 0)
                            lastSelfMeleeAction = p.action;
                        if (localPredictedMeleeAction != 0
                            && (p.action != localPredictedMeleeAction || dead || p.bodyState >= 2
                                || p.phase == 0 || p.phase == 4))
                            localPredictedMeleeAction = 0;
                        skipSelfMelee = localPredictedMeleeAction != 0 && p.action == localPredictedMeleeAction
                            && !dead && p.bodyState == 1;
                        world->getPlayer().setServerMeleeBusy(skipSelfMelee && p.phase >= 1 && p.phase <= 3);
                    }
                    const bool meleeOk = skipSelfMelee
                        ? animation->setCommittedMelee({}, 0, 0, 0, 0)
                        : animation->setCommittedMelee(p.group, dead || p.bodyState >= 2 ? 0 : p.phase,
                            p.direction, p.strength, p.completion);
                    if (!meleeOk
                        || !animation->setCommittedCast(casting, p.castRange, p.castFrame, p.castRelease, p.castStop)
                        || !animation->setCommittedBody(dead ? (deathGroup ? 5 : 0) : p.bodyState,
                            p.bodyFrame, dead ? deathGroup : p.hitGroup)) return false;
                    if (replica != nullptr)
                    {
                        const unsigned activeCharge = (!dead && p.bodyState == 1 && !casting
                            && !(p.phase >= 1 && p.phase <= 3)) ? p.chargeState : 0u;
                        if (!replicatedActorResultAccepted(replica->setCharge(p.group, activeCharge,
                                activeCharge ? p.chargeCompletion : 0.f)))
                            return false;
                        (void)replica->setDrawState(dead ? 0u : p.drawState);
                        const auto soundKey = std::pair(kind, id);
                        if (!dead && p.bodyState == 1 && p.action != 0 && p.phase >= 2 && p.phase <= 3
                            && p.group != "bowandarrow" && p.group != "crossbow")
                        {
                            auto& prev = lastSwingSoundPhase[soundKey];
                            if (std::get<0>(prev) != p.life || std::get<1>(prev) != p.action || std::get<2>(prev) < 2)
                            {
                                prev = {p.life, p.action, p.phase};
                                const float volume = 0.98f + p.strength * 0.02f;
                                const float pitch = 0.75f + p.strength * 0.4f;
                                MWBase::Environment::get().getSoundManager()->playSound3D(
                                    ptr, ESM::RefId::stringRefId("Weapon Swish"), volume, pitch);
                            }
                        }
                        else if (p.action == 0 || p.phase == 0 || dead)
                            lastSwingSoundPhase.erase(soundKey);
                    }
                    if (dead && !deathGroup && ptr != world->getPlayerPtr()
                        && animation->hasAnimation("death1") && !animation->getInfo("death1"))
                        animation->play("death1", 1, MWRender::BlendMask_All, false, 1.f, "start", "stop", 0.f, 0, false);
                    const auto group = dead ? p.group : p.bodyState == 2 ? std::string("knockout") : p.bodyState == 3 ? std::string("knockdown")
                        : p.bodyState == 4 ? "hit" + std::to_string(p.hitGroup)
                        : casting ? (animation->hasAnimation("spellcast") ? "spellcast" : "attack1") : p.group;
                    const float clipTime = group.empty() ? -1.f : animation->getCurrentTime(group);
                    std::string startKey = "start";
                    if (casting && group == "spellcast")
                    {
                        const std::array<std::string, 3> ranges{"self", "touch", "target"};
                        startKey = ranges[p.castRange] + (p.castFrame < p.castRelease ? " start" : " release");
                    }
                    else if (!casting && (group.starts_with("attack") || group.starts_with("swimattack")))
                    {
                        if (p.phase == 3 && animation->getTextKeyTime(group + ": hit") >= 0.f) startKey = "hit";
                    }
                    else if (!casting && p.bodyState == 1 && p.phase >= 1 && p.phase <= 3)
                    {
                        const bool shoot = group == "bowandarrow" || group == "crossbow" || group == "throwweapon";
                        const std::array<std::string, 3> directions{"chop", "slash", "thrust"};
                        startKey = (shoot ? "shoot" : directions[p.direction]) + std::string(" ")
                            + (p.phase == 1 ? "start" : p.phase == 2 ? "max attack"
                                : shoot ? "follow start"
                                    : std::string(MWMechanics::attackFollowStrength(p.strength)) + " follow start");
                    }
                    const float clipStart = group.empty() ? -1.f : animation->getTextKeyTime(group + ": " + startKey);
                    // First/third-person resources have different absolute KF origins.
                    poseEvidence.push_back({p, actorTimeline.tick(), clipTime < 0 || clipStart < 0
                        ? -1.f : clipTime - clipStart});
                    return true;
                };
                if (!apply(world->getPlayerPtr(), world->getAnimation(world->getPlayerPtr()), nullptr, 1, combatSnapshot->selfPlayerId().value()))
                { Log(Debug::Error) << "TES3MP self combat presentation rejected"; return ProviderResult::PresentationFailed; }
                for (auto& [id, remote] : nativeRemotes)
                    if (remote.actor && remote.actor->ptr().getRefData().getBaseNode() && !apply(remote.actor->ptr(), remote.actor->animation(), remote.actor.get(), 2, id))
                    { Log(Debug::Error) << "TES3MP NPC combat presentation rejected"; return ProviderResult::PresentationFailed; }
                for (auto& [id, remote] : remotes)
                {
                    if (!remote.actor || !remote.lastObserved)
                        continue;
                    const auto peerId = remote.lastObserved->playerId();
                    if (const auto sampled = actorTimeline.sample(1, peerId.value());
                        sampled && sampled->werewolf != remote.werewolf && mapping && remote.cell)
                    {
                        std::vector<ESM::RefId> records;
                        if (!sampled->werewolf && remote.authoritativeEquipment)
                        {
                            for (const auto& prototype : remote.equipment)
                            {
                                if (!prototype) continue;
                                const auto* local = itemMapping(*prototype);
                                const auto native = nativeItemRecords.find(prototype->value());
                                if (native != nativeItemRecords.end())
                                    records.push_back(native->second);
                                else if (local)
                                    records.push_back(refId(local->record));
                            }
                        }
                        const ESM::NPC* peerBody = characterBodies && playerBodies.contains(peerId)
                            ? &playerBodies.at(peerId) : nullptr;
                        auto [actorResult, rebuilt] = MWRender::ReplicatedActor::create(*world->getRenderingManager(),
                            *MWBase::Environment::get().getESMStore(), refId(mapping->avatarNpc), *remote.cell,
                            remote.actor->ptr().getRefData().getPosition(),
                            remote.authoritativeEquipment
                                ? std::optional(std::span<const ESM::RefId>(records))
                                : (characterBodies ? std::optional(std::span<const ESM::RefId>{}) : std::nullopt),
                            1.f, peerBody, sampled->werewolf);
                        if (MWRender::replicatedActorResultAccepted(actorResult) && rebuilt)
                        {
                            (void)rebuilt->preserveLocomotionFrom(*remote.actor);
                            remote.actor = std::move(rebuilt);
                            remote.werewolf = sampled->werewolf;
                            (void)applyRemotePlayerCombat(*remote.actor, peerId, *combatSnapshot);
                        }
                    }
                    if (!apply(remote.actor->ptr(), remote.actor->animation(), remote.actor.get(), 1, peerId.value()))
                    { Log(Debug::Error) << "TES3MP peer combat presentation rejected"; return ProviderResult::PresentationFailed; }
                }
                for (auto& [id, remote] : actorRemotes)
                    if (remote.actor && remote.lastObserved && !apply(remote.actor->ptr(), remote.actor->animation(), remote.actor.get(), 2, remote.lastObserved->actorId().value()))
                    { Log(Debug::Error) << "TES3MP actor combat presentation rejected"; return ProviderResult::PresentationFailed; }
            }
            else
                world->getPlayer().setServerMeleeBusy(false);
            if (combatSnapshot)
            {
                const std::array effects{ESM::MagicEffect::Invisibility, ESM::MagicEffect::Chameleon,
                    ESM::MagicEffect::Light, ESM::MagicEffect::NightEye, ESM::MagicEffect::DetectAnimal,
                    ESM::MagicEffect::DetectEnchantment, ESM::MagicEffect::DetectKey,
                    ESM::MagicEffect::Charm};
                const std::array movementEffects{ESM::MagicEffect::WaterBreathing, ESM::MagicEffect::SwiftSwim,
                    ESM::MagicEffect::WaterWalking, ESM::MagicEffect::Burden, ESM::MagicEffect::Feather,
                    ESM::MagicEffect::Jump, ESM::MagicEffect::Levitate, ESM::MagicEffect::SlowFall};
                const auto apply = [&](const ActorPresentationSnapshot& pose, const MWWorld::Ptr& ptr,
                    MWRender::Animation* animation) {
                    if (ptr.isEmpty() || !animation) return false;
                    auto& magic = ptr.getClass().getCreatureStats(ptr).getMagicEffects();
                    for (size_t i = 0; i < effects.size(); ++i)
                    {
                        const auto current = magic.getOrDefault(effects[i]);
                        const float actual = i == 0 ? current.getModifier() : current.getMagnitude();
                        magic.add(MWMechanics::EffectKey(effects[i]),
                            MWMechanics::EffectParam(pose.visibility[i] - actual));
                    }
                    const auto telekinesis = magic.getOrDefault(ESM::MagicEffect::Telekinesis);
                    magic.add(MWMechanics::EffectKey(ESM::MagicEffect::Telekinesis),
                        MWMechanics::EffectParam(pose.telekinesis - telekinesis.getMagnitude()));
                    if (pose.movementOwned)
                        for (size_t i = 0; i < movementEffects.size(); ++i)
                        {
                            const auto current = magic.getOrDefault(movementEffects[i]);
                            magic.add(MWMechanics::EffectKey(movementEffects[i]),
                                MWMechanics::EffectParam(pose.movement[i] - current.getMagnitude()));
                        }
                    animation->setLightEffect(pose.visibility[2]);
                    const float invisibility = pose.visibility[0] > 0.f
                        ? (pose.kind == 1 && pose.id == combatSnapshot->selfPlayerId().value() ? 0.25f : 0.05f)
                        : 1.f;
                    const float chameleon = pose.visibility[1] > 0.f
                        ? std::clamp(1.f - pose.visibility[1] / 100.f, 0.25f, 0.75f) : 1.f;
                    animation->setAlpha(invisibility * chameleon);
                    const auto key = std::pair(pose.kind, pose.id);
                    auto& previous = visualLoops[key];
                    for (const auto effect : previous.second)
                        if (previous.first != pose.life
                            || !std::ranges::binary_search(pose.visualEffects, effect))
                            animation->removeEffect(continuousVisualId(effect));
                    for (const auto effect : pose.visualEffects)
                    {
                        if (previous.first == pose.life
                            && std::ranges::binary_search(previous.second, effect)) continue;
                        const auto* visual = world->getStore().get<ESM::MagicEffect>().search(
                            ESM::MagicEffect::indexToRefId(effect));
                        if (!visual || !(visual->mData.mFlags & ESM::MagicEffect::ContinuousVfx)) return false;
                        MWMechanics::playEffects(ptr, *visual, false, true, continuousVisualId(effect));
                    }
                    previous = {pose.life, pose.visualEffects};
                    return true;
                };
                for (const auto& pose : combatSnapshot->presentation())
                {
                    if (pose.kind == 1 && pose.id == combatSnapshot->selfPlayerId().value())
                    {
                        auto ptr = world->getPlayerPtr();
                        if (!apply(pose, ptr, world->getAnimation(ptr)))
                        { Log(Debug::Error) << "TES3MP self effect presentation rejected"; return ProviderResult::PresentationFailed; }
                        world->getRenderingManager()->setNightEyeFactor(std::min(1.f, pose.visibility[3] / 100.f));
                        continue;
                    }
                    bool found = false;
                    if (pose.kind == 2)
                    {
                        const auto native = nativeRemotes.find(pose.id);
                        if (native != nativeRemotes.end() && native->second.actor)
                            found = apply(pose, native->second.actor->ptr(), native->second.actor->animation());
                        for (auto& [id, remote] : actorRemotes)
                            if (!found && remote.actor && remote.lastObserved
                                && remote.lastObserved->actorId().value() == pose.id)
                                found = apply(pose, remote.actor->ptr(), remote.actor->animation());
                    }
                    else for (auto& [id, remote] : remotes)
                        if (!found && remote.actor && remote.lastObserved
                            && remote.lastObserved->playerId().value() == pose.id)
                            found = apply(pose, remote.actor->ptr(), remote.actor->animation());
                    // Appearance may follow the combat snapshot; its next render samples it.
                }
                for (auto it = visualLoops.begin(); it != visualLoops.end();)
                {
                    const auto [kind, id] = it->first;
                    if (std::ranges::any_of(combatSnapshot->presentation(), [&](const auto& pose) {
                            return pose.kind == kind && pose.id == id;
                        })) { ++it; continue; }
                    MWRender::Animation* animation = nullptr;
                    if (kind == 1 && id == combatSnapshot->selfPlayerId().value())
                        animation = world->getAnimation(world->getPlayerPtr());
                    else if (kind == 1)
                    {
                        for (auto& [entity, remote] : remotes)
                            if (remote.actor && remote.lastObserved && remote.lastObserved->playerId().value() == id)
                                animation = remote.actor->animation();
                    }
                    else
                    {
                        const auto native = nativeRemotes.find(id);
                        if (native != nativeRemotes.end() && native->second.actor)
                            animation = native->second.actor->animation();
                        for (auto& [entity, remote] : actorRemotes)
                            if (remote.actor && remote.lastObserved && remote.lastObserved->actorId().value() == id)
                                animation = remote.actor->animation();
                    }
                    if (animation)
                        for (const auto effect : it->second.second)
                            animation->removeEffect(continuousVisualId(effect));
                    it = visualLoops.erase(it);
                }
            }
            const auto replicaSwimming = [&](const MWWorld::Ptr& ptr, const ESM::Position& targetPos) -> bool {
                if (ptr.isEmpty() || !ptr.isInCell())
                    return false;
                const MWWorld::CellStore* cell = ptr.getCell();
                if (!cell || !cell->getCell()->hasWater())
                    return false;
                const auto* swimScale = world->getStore().get<ESM::GameSetting>().search("fSwimHeightScale");
                const float ratio = swimScale ? swimScale->mValue.getFloat() : 0.9f;
                float halfZ = world->getHalfExtents(ptr, true).z();
                if (!(halfZ > 0.f) || !std::isfinite(halfZ))
                    halfZ = 64.f * ptr.getCellRef().getScale();
                return targetPos.pos[2] + ratio * 2.f * halfZ < cell->getWaterLevel();
            };
            for (auto& [identity, remote] : leveledActors)
            {
                if (!remote.actor->ptr().getRefData().getBaseNode()) continue; // Recreated on scene reentry.
                float seconds = 0;
                if (remote.lastAdvance && now >= *remote.lastAdvance)
                    seconds = std::min(1.f, float(now.nanoseconds() - remote.lastAdvance->nanoseconds()) / 1e9f);
                remote.lastAdvance = now;
                const auto pos = remote.actor->ptr().getRefData().getPosition();
                (void)remote.actor->setSwimming(replicaSwimming(remote.actor->ptr(), pos));
                const auto result = remote.actor->update(pos,
                    MWRender::ReplicatedActorLocomotion::Idle, seconds);
                if (!MWRender::replicatedActorResultAccepted(result)) return mapReplicatedActorResult(result);
            }
            for (auto& [entity, remote] : remotes)
            {
                (void)entity;
                auto pose = remote.motion.advance(now, presentationTick);
                if (!pose)
                {
                    Log(Debug::Error) << "TES3MP replicated actor motion resolve failed: entity=" << entity.value();
                    return ProviderResult::PresentationFailed;
                }
                float animationSeconds = 0.f;
                if (remote.lastAdvance && now >= *remote.lastAdvance)
                    animationSeconds = static_cast<float>(now.nanoseconds() - remote.lastAdvance->nanoseconds()) / 1e9f;
                remote.lastAdvance = now;
                const auto openmwPos = toOpenMW(*pose);
                (void)remote.actor->setSwimming(replicaSwimming(remote.actor->ptr(), openmwPos));
                const MWRender::ReplicatedActorResult actorResult = remote.actor->update(
                    openmwPos, toOpenMW(remoteLocomotionAnimation(*pose)), animationSeconds);
                const ProviderResult result = mapReplicatedActorResult(actorResult);
                if (result != ProviderResult::Accepted)
                {
                    Log(Debug::Error) << "TES3MP replicated actor update failed: entity=" << entity.value()
                                      << " result=" << replicatedActorResultName(actorResult);
                    return result;
                }
            }
            for (auto& [id, remote] : nativeRemotes)
            {
                if (!remote.actor->ptr().getRefData().getBaseNode()) continue;
                auto pose=remote.motion.advance(now, presentationTick);
                if (!pose) return ProviderResult::PresentationFailed;
                const float seconds=remote.lastAdvance && now>=*remote.lastAdvance
                    ? float(now.nanoseconds()-remote.lastAdvance->nanoseconds())/1e9f : 0.f;
                remote.lastAdvance=now;
                const auto openmwPos = toOpenMW(*pose);
                (void)remote.actor->setSwimming(replicaSwimming(remote.actor->ptr(), openmwPos));
                const auto result=remote.actor->update(openmwPos,toOpenMW(remoteLocomotionAnimation(*pose)),seconds);
                if (!MWRender::replicatedActorResultAccepted(result)) return mapReplicatedActorResult(result);
            }
            for (auto& [entity, remote] : actorRemotes)
            {
                auto pose = remote.motion.advance(now, presentationTick);
                if (!pose)
                    return ProviderResult::PresentationFailed;
                float animationSeconds = 0.f;
                if (remote.lastAdvance && now >= *remote.lastAdvance)
                    animationSeconds = static_cast<float>(now.nanoseconds() - remote.lastAdvance->nanoseconds()) / 1e9f;
                remote.lastAdvance = now;
                const auto openmwPos = toOpenMW(*pose);
                (void)remote.actor->setSwimming(replicaSwimming(remote.actor->ptr(), openmwPos));
                const auto actorResult = remote.actor->update(
                    openmwPos, toOpenMW(remoteLocomotionAnimation(*pose)), animationSeconds);
                const auto result = mapReplicatedActorResult(actorResult);
                if (result != ProviderResult::Accepted)
                {
                    Log(Debug::Error) << "TES3MP replicated content actor update failed: entity=" << entity.value()
                                      << " result=" << replicatedActorResultName(actorResult);
                    return result;
                }
            }
            return ProviderResult::Accepted;
        }

        static MWWorld::Ptr findDoorInCell(
            MWWorld::CellStore& cell, std::uint32_t refNumIndex, std::int32_t contentFile)
        {
            MWWorld::Ptr found;
            cell.forEachType<ESM::Door>([&](const MWWorld::Ptr& ptr) {
                const auto refNum = ptr.getCellRef().getRefNum();
                if (refNum.mIndex == refNumIndex && (contentFile < 0 || refNum.mContentFile == contentFile))
                {
                    found = ptr;
                    return false;
                }
                return true;
            });
            return found;
        }

        static MWWorld::Ptr findActiveDoor(std::uint32_t refNumIndex, std::int32_t contentFile)
        {
            auto scene = MWBase::Environment::get().getWorldScene();
            auto* current = scene->getCurrentCell();
            if (current)
            {
                auto ptr = findDoorInCell(*current, refNumIndex, contentFile);
                if (!ptr.isEmpty())
                    return ptr;
            }
            for (auto* cell : scene->getActiveCells())
            {
                if (cell && cell != current)
                {
                    auto ptr = findDoorInCell(*cell, refNumIndex, contentFile);
                    if (!ptr.isEmpty())
                        return ptr;
                }
            }
            return {};
        }

        static MWWorld::Ptr findContainerInCell(
            MWWorld::CellStore& cell, std::uint32_t refNumIndex, std::int32_t contentFile)
        {
            MWWorld::Ptr found;
            const auto visit = [&](const MWWorld::Ptr& ptr) {
                const auto refNum = ptr.getCellRef().getRefNum();
                if (refNum.mIndex == refNumIndex && (contentFile < 0 || refNum.mContentFile == contentFile))
                {
                    found = ptr;
                    return false;
                }
                return true;
            };
            cell.forEachType<ESM::Container>(visit);
            if (found.isEmpty()) cell.forEachType<ESM::NPC>(visit);
            if (found.isEmpty()) cell.forEachType<ESM::Creature>(visit);
            return found;
        }

        static MWWorld::Ptr findActiveContainer(std::uint32_t refNumIndex, std::int32_t contentFile)
        {
            auto scene = MWBase::Environment::get().getWorldScene();
            if (!scene)
                return {};
            auto* current = scene->getCurrentCell();
            if (current)
            {
                auto ptr = findContainerInCell(*current, refNumIndex, contentFile);
                if (!ptr.isEmpty())
                    return ptr;
            }
            for (auto* cell : scene->getActiveCells())
                if (cell && cell != current)
                {
                    auto ptr = findContainerInCell(*cell, refNumIndex, contentFile);
                    if (!ptr.isEmpty())
                        return ptr;
                }
            return {};
        }

        const DesktopItemPrototypeMapping* itemMapping(ItemPrototypeId id) const noexcept
        {
            if (!mapping)
                return nullptr;
            const auto found
                = std::ranges::lower_bound(mapping->itemPrototypes, id, {}, &DesktopItemPrototypeMapping::id);
            return found != mapping->itemPrototypes.end() && found->id == id ? &*found : nullptr;
        }

        std::optional<ItemPrototypeId> itemPrototype(const MWWorld::Ptr& ptr) const noexcept
        {
            if (!mapping || ptr.isEmpty())
                return std::nullopt;
            const auto found = std::ranges::find_if(mapping->itemPrototypes,
                [&](const auto& item) { return refId(item.record) == ptr.getCellRef().getRefId(); });
            if (found != mapping->itemPrototypes.end()) return found->id;
            const auto id = MWWorld::inventoryRecordId(ptr.getCellRef().getRefId());
            return nativeItemRecords.contains(id) ? ItemPrototypeId::fromValue(id) : std::nullopt;
        }

        std::optional<ContainerId> containerId(const MWWorld::Ptr& ptr) const noexcept
        {
            if (!mapping || ptr.isEmpty())
                return std::nullopt;
            for (const auto& [placement, remote] : nativeRemotes)
                if (remote.actor && remote.actor->ptr() == ptr)
                    if (const auto id = ContainerId::fromValue(placement); id && observedContainerRevisions.contains(*id))
                        return id;
            const auto refNum = ptr.getCellRef().getRefNum();
            const auto found = std::ranges::find_if(mapping->containers, [&](const auto& container) {
                return container.refNumIndex == refNum.mIndex
                    && (container.refNumContentFile < 0 || container.refNumContentFile == refNum.mContentFile);
            });
            const auto placed = MWWorld::placedRefId(refNum, MWBase::Environment::get().getWorld()->getContentFiles());
            if (placed)
                if (const auto id = ContainerId::fromValue(*placed); id && observedContainerRevisions.contains(*id))
                    return id;
            return found == mapping->containers.end() ? std::nullopt : std::optional(found->id);
        }

        const ObservedInventoryStack* observedStack(const MWWorld::Ptr& ptr) const noexcept
        {
            const auto found = std::ranges::find_if(
                observedInventoryStacks, [&](const auto& value) { return value.second.ptr == ptr; });
            return found == observedInventoryStacks.end() ? nullptr : &found->second;
        }

        static Position3 playerOrigin()
        {
            const auto& pos = MWBase::Environment::get().getWorld()->getPlayerPtr().getRefData().getPosition();
            return Position3(static_cast<std::int64_t>(std::round(pos.pos[0] * PositionScale)),
                static_cast<std::int64_t>(std::round(pos.pos[1] * PositionScale)),
                static_cast<std::int64_t>(std::round(pos.pos[2] * PositionScale)));
        }

        template <class Sink>
        std::optional<MWWorld::Ptr> materializeItem(const CanonicalItemStack& stack, Sink&& sink) const
        {
            const auto* local = itemMapping(stack.prototypeId);
            const auto native = nativeItemRecords.find(stack.prototypeId.value());
            const bool isNative = native != nativeItemRecords.end();
            if ((!local && !isNative) || stack.count > static_cast<std::uint32_t>(std::numeric_limits<int>::max())
                || (!isNative && stack.condition > static_cast<std::uint32_t>(std::numeric_limits<int>::max())))
                return std::nullopt;
            MWWorld::ManualRef reference(
                *MWBase::Environment::get().getESMStore(), isNative ? native->second : refId(local->record), static_cast<int>(stack.count));
            auto ptr = reference.getPtr();
            ptr.getCellRef().setCount(static_cast<int>(stack.count));
            if (isNative)
            {
                const auto record = MWWorld::inventoryItemRecord(
                    *MWBase::Environment::get().getESMStore(), ptr.getCellRef().getRefId());
                if (!ptr.getClass().getScript(ptr).empty()
                    && !MWWorld::scriptedRangedItem(record) && !MWWorld::passiveScriptedItem(record))
                    return std::nullopt;
                const auto charge = std::bit_cast<float>(stack.enchantmentCharge);
                const auto condition = std::bit_cast<int32_t>(stack.condition);
                if (!std::isfinite(charge) || charge < -1
                    || (condition < -1 && !(record.mType == ESM::Light::sRecordId
                        && std::isfinite(std::bit_cast<float>(condition)) && std::bit_cast<float>(condition) >= -1.f)))
                    return std::nullopt;
                ptr.getCellRef().setCharge(condition);
                ptr.getCellRef().setEnchantmentCharge(charge);
            }
            else if (ptr.getClass().hasItemHealth(ptr))
                ptr.getCellRef().setCharge(static_cast<int>(stack.condition));
            if (!isNative && !ptr.getClass().getEnchantment(ptr).empty())
                ptr.getCellRef().setEnchantmentCharge(static_cast<float>(stack.enchantmentCharge));
            if (stack.soulPrototype)
            {
                if (isNative)
                {
                    const auto soul = nativeSoulRecords.find(stack.soulPrototype->value());
                    if (soul == nativeSoulRecords.end()) return std::nullopt;
                    ptr.getCellRef().setSoul(soul->second);
                }
                else
                {
                    if (!mapping)
                        return std::nullopt;
                    const auto soul = std::ranges::lower_bound(
                        mapping->actorPrototypes, *stack.soulPrototype, {}, &DesktopActorPrototypeMapping::id);
                    if (soul == mapping->actorPrototypes.end() || soul->id != *stack.soulPrototype)
                        return std::nullopt;
                    ptr.getCellRef().setSoul(refId(soul->record));
                }
            }
            return std::forward<Sink>(sink)(ptr);
        }

        ProviderResult applyCharacterProfile(const CharacterProfile& profile)
        {
            if (!profile.appearance() || !profile.characterClass() || !profile.birthsign())
                return ProviderResult::ContentMappingFailed;
            const auto& appearance = *profile.appearance();
            const auto* race = characterRecord<ESM::Race>(appearance.race);
            const auto* head = characterRecord<ESM::BodyPart>(appearance.head);
            const auto* hair = characterRecord<ESM::BodyPart>(appearance.hair);
            const auto* sign = characterRecord<ESM::BirthSign>(*profile.birthsign());
            if (!race || !head || !hair || !sign) return ProviderResult::ContentMappingFailed;
            ESM::Class selectedClass;
            if (const auto* predefined = std::get_if<ClassRecordId>(&*profile.characterClass()))
            {
                const auto* record = characterRecord<ESM::Class>(*predefined);
                if (!record) return ProviderResult::ContentMappingFailed;
                selectedClass = *record;
            }
            else
            {
                const auto& custom = std::get<CustomClassDefinition>(*profile.characterClass());
                selectedClass.blank();
                selectedClass.mName = custom.name;
                selectedClass.mDescription = custom.description;
                selectedClass.mData.mSpecialization = static_cast<int>(custom.specialization);
                selectedClass.mData.mIsPlayable = 1;
                for (size_t i = 0; i < custom.favoredAttributes.size(); ++i)
                    selectedClass.mData.mAttribute[i] = custom.favoredAttributes[i];
                for (size_t i = 0; i < custom.minorSkills.size(); ++i)
                {
                    selectedClass.mData.mSkills[i][0] = custom.minorSkills[i];
                    selectedClass.mData.mSkills[i][1] = custom.majorSkills[i];
                }
            }
            std::vector<ESM::RefId> spells;
            for (const auto id : profile.derived().startingSpells)
            {
                const auto* spell = characterRecord<ESM::Spell>(id);
                if (!spell) return ProviderResult::ContentMappingFailed;
                spells.push_back(spell->mId);
            }
            const auto& environment = MWBase::Environment::get();
            const auto multiplier = environment.getESMStore()->get<ESM::GameSetting>()
                .find("fPCbaseMagickaMult")->mValue.getFloat();
            if (!std::isfinite(multiplier) || multiplier < 0 || multiplier > 1000)
                return ProviderResult::ContentMappingFailed;
            auto mechanics = environment.getMechanicsManager();
            mechanics->setPlayerName(profile.name());
            mechanics->setPlayerRace(race->mId, appearance.sex == CharacterSex::Male, head->mId, hair->mId);
            if (selectedClass.mId.empty()) mechanics->setPlayerClass(selectedClass);
            else mechanics->setPlayerClass(selectedClass.mId);
            mechanics->setPlayerBirthsign(sign->mId);
            const auto player = environment.getWorld()->getPlayerPtr();
            auto& stats = player.getClass().getNpcStats(player);
            for (size_t i = 0; i < profile.derived().attributes.size(); ++i)
            {
                const auto attrId = ESM::Attribute::indexToRefId(int(i));
                MWMechanics::AttributeValue value = stats.getAttribute(attrId);
                value.setBase(profile.derived().attributes[i]);
                stats.setAttribute(attrId, value, multiplier);
            }
            for (size_t i = 0; i < profile.derived().skills.size(); ++i)
                stats.getSkill(ESM::Skill::indexToRefId(int(i))).setBase(profile.derived().skills[i]);
            stats.getSpells().clear(false);
            for (const auto& spell : spells) stats.getSpells().add(spell, false);
            // Stock body assembly can create starter equipment. The next call
            // must install the authoritative inventory even when its revision
            // equals the pre-completion empty image.
            observedPlayerInventoryRevision.reset();
            environment.getWindowManager()->getInventoryWindow()->rebuildAvatar();
            return ProviderResult::Accepted;
        }

        ProviderResult applyInventory(const ReliablePlayerInventoryBaseline& player,
            std::span<const ReliableContainerInventoryBaseline> containers,
            const ReliableGroundItemBaseline& groundItems, const LatestWinsEquipmentSnapshot& equipment, MonotonicInstant receivedAt)
        {
            if (!mapping)
                return ProviderResult::ContentMappingFailed;
            auto world = MWBase::Environment::get().getWorld();
            if (!world)
                return ProviderResult::PresentationFailed;

            if (nativeItemRecords.empty() && (groundItems.nativeWorld || std::ranges::any_of(containers,
                    [](const auto& container) { return (container.container.value() & MWWorld::PlacedRefTag) != 0; })))
            {
                nativeItemRecords = MWWorld::inventoryRecords(*MWBase::Environment::get().getESMStore());
                nativeSoulRecords = MWWorld::inventorySoulRecords(*MWBase::Environment::get().getESMStore());
            }

            if (!observedPlayerInventoryRevision || *observedPlayerInventoryRevision != player.revision)
            {
                auto playerPtr = world->getPlayerPtr();
                auto& inventory = playerPtr.getClass().getInventoryStore(playerPtr);
                const bool native = !nativeItemRecords.empty();
                std::optional<ItemStackId> preservedSelectedEnchant;
                if (const auto selectedEnchant = inventory.getSelectedEnchantItem(); selectedEnchant != inventory.end())
                    if (const auto* observed = observedStack(*selectedEnchant))
                        preservedSelectedEnchant = observed->stack.stackId;
                // Rebuilding can reuse a presentation node for a different
                // remote stack. End any drag while its old identity still holds.
                MWBase::Environment::get().getWindowManager()->getInventoryWindow()->cancelDrag();
                // Stock add merges an equipped copy with a newly received copy
                // while the slots are temporarily empty. A native baseline owns
                // both stack identities and slots; install it without restacking.
                if (native)
                    inventory.clearAuthoritative(world->getLocalScripts());
                else
                {
                    inventory.unequipAll();
                    inventory.clear();
                }
                std::erase_if(observedInventoryStacks,
                    [](const auto& value) { return !value.second.container && !value.second.ground; });
                for (const auto& stack : player.stacks)
                {
                    auto local = materializeItem(stack, [&](const MWWorld::Ptr& ptr) {
                        if (native)
                            return *inventory.addAuthoritative(ptr, static_cast<int>(stack.count),
                                *MWBase::Environment::get().getWorldModel());
                        return *inventory.add(ptr, static_cast<int>(stack.count), false);
                    });
                    if (!local)
                        return ProviderResult::ContentMappingFailed;
                    const auto [stored, inserted] = observedInventoryStacks.emplace(stack.stackId,
                        ObservedInventoryStack{ stack, *local, std::nullopt, false, std::nullopt, std::nullopt });
                    if (!inserted)
                    {
                        Log(Debug::Error) << "TES3MP player inventory has duplicate stack ID=" << stack.stackId.value();
                        return ProviderResult::ContentMappingFailed;
                    }
                    if (std::ranges::any_of(observedInventoryStacks, [&](const auto& value) {
                            return value.first != stored->first && value.second.ptr == stored->second.ptr;
                        }))
                    {
                        Log(Debug::Error) << "TES3MP player inventory merged distinct stacks for record="
                                          << local->getCellRef().getRefId();
                        return ProviderResult::ContentMappingFailed;
                    }
                }
                std::vector<std::pair<int, MWWorld::Ptr>> slots;
                std::optional<ItemStackId> newCarriedRightStack;
                for (const auto& binding : player.equipment)
                {
                    const auto stored = observedInventoryStacks.find(binding.stackId);
                    if (stored == observedInventoryStacks.end() || stored->second.container || stored->second.ground)
                        return ProviderResult::PresentationFailed;
                    if (static_cast<int>(binding.slot) == MWWorld::InventoryStore::Slot_CarriedRight)
                        newCarriedRightStack = binding.stackId;
                    if (native)
                    {
                        slots.emplace_back(static_cast<int>(binding.slot), stored->second.ptr);
                        continue;
                    }
                    auto iter = inventory.begin();
                    for (; iter != inventory.end() && *iter != stored->second.ptr; ++iter)
                    {
                    }
                    if (iter == inventory.end())
                        return ProviderResult::PresentationFailed;
                    inventory.equip(static_cast<int>(binding.slot), iter);
                }
                if (native)
                    inventory.applyAuthoritativeEquipment(slots, MWBase::Environment::get().getESMStore());
                if (observedPlayerInventoryRevision && newCarriedRightStack
                    && newCarriedRightStack != observedPlayerCarriedRightStack)
                {
                    if (const auto rightIt = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedRight);
                        rightIt != inventory.end())
                    {
                        const ESM::RefId rightId = rightIt->getCellRef().getRefId();
                        const auto& gmstStore = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>();
                        static const std::array boundWeaponEffects{
                            ESM::MagicEffect::BoundBattleAxe, ESM::MagicEffect::BoundDagger,
                            ESM::MagicEffect::BoundLongbow, ESM::MagicEffect::BoundLongsword,
                            ESM::MagicEffect::BoundMace, ESM::MagicEffect::BoundSpear
                        };
                        bool isBoundWeapon = false;
                        for (const auto& effectId : boundWeaponEffects)
                            for (const auto settingName : MWMechanics::boundEquipmentSettings(effectId))
                                if (const auto* gmst = gmstStore.search(ESM::RefId::stringRefId(settingName));
                                    gmst && ESM::RefId::stringRefId(gmst->mValue.getString()) == rightId)
                                    isBoundWeapon = true;
                        if (isBoundWeapon)
                        {
                            const auto& stats = playerPtr.getClass().getCreatureStats(playerPtr);
                            if (!stats.isDead() && stats.getDrawState() != MWMechanics::DrawState::Weapon)
                                world->getPlayer().setDrawState(MWMechanics::DrawState::Weapon);
                        }
                    }
                }
                observedPlayerCarriedRightStack = newCarriedRightStack;
                if (preservedSelectedEnchant)
                {
                    if (const auto stored = observedInventoryStacks.find(*preservedSelectedEnchant);
                        stored != observedInventoryStacks.end() && !stored->second.container && !stored->second.ground)
                    {
                        auto iter = inventory.begin();
                        for (; iter != inventory.end() && *iter != stored->second.ptr; ++iter)
                        {
                        }
                        if (iter != inventory.end())
                        {
                            inventory.setSelectedEnchantItem(iter);
                            MWBase::Environment::get().getWindowManager()->setSelectedEnchantItem(stored->second.ptr);
                        }
                    }
                }
                // An empty baseline has no add/equip callbacks to refresh the
                // GUI. Notify once the complete committed inventory is installed.
                MWBase::Environment::get().getWindowManager()->inventoryUpdated(playerPtr);
                observedPlayerInventoryRevision = player.revision;
                Log(Debug::Verbose) << "TES3MP player inventory installed: revision=" << player.revision.value()
                                    << " stacks=" << player.stacks.size() << " equipped=" << player.equipment.size();
            }

            // A reconnect can deliver the corpse baseline before any local
            // native actor replica exists. Materialize equipment/motion first
            // so its moved inventory owner resolves to the same replica.
            if (std::ranges::any_of(containers, [&](const auto& baseline) {
                    return (baseline.container.value() & MWWorld::PlacedRefTag)
                        && !nativeRemotes.contains(baseline.container.value());
                }))
            {
                const auto applied = applyPublicEquipment(equipment, receivedAt);
                if (applied != ProviderResult::Accepted) return applied;
            }
            std::map<ContainerId, ContainerRevision> desiredContainers;
            for (const auto& baseline : containers)
            {
                desiredContainers.emplace(baseline.container, baseline.revision);
                const auto prior = observedContainerRevisions.find(baseline.container);
                const auto priorContact = observedContainerContacts.find(baseline.container);
                if (prior != observedContainerRevisions.end() && prior->second == baseline.revision
                    && priorContact != observedContainerContacts.end()
                    && priorContact->second == baseline.contactRevision)
                    continue;
                const auto localMapping = std::ranges::lower_bound(
                    mapping->containers, baseline.container, {}, &DesktopContainerMapping::id);
                MWWorld::Ptr ptr;
                if (localMapping != mapping->containers.end() && localMapping->id == baseline.container)
                    ptr = findActiveContainer(localMapping->refNumIndex, localMapping->refNumContentFile);
                else if (baseline.container.value() & MWWorld::PlacedRefTag)
                {
                    const auto ref = MWWorld::localPlacedRef(baseline.container.value(), world->getContentFiles());
                    if (!ref) return ProviderResult::ContentMappingFailed;
                    ptr = findActiveContainer(ref->mIndex, ref->mContentFile);
                    if (!ptr.isEmpty() && ptr.getCell() != resolveCell(baseline.cell, *mapping))
                        return ProviderResult::ContentMappingFailed;
                    const auto remote = nativeRemotes.find(baseline.container.value());
                    if (remote != nativeRemotes.end())
                    {
                        // A moving NPC's source placement stays at its authored
                        // position; its corpse inventory belongs to the replica.
                        if (ptr.isEmpty() || remote->second.source != ptr || !remote->second.actor)
                            return ProviderResult::ContentMappingFailed;
                        ptr = remote->second.actor->ptr();
                    }
                    else if (!ptr.isEmpty())
                    {
                        const auto& p = ptr.getCellRef().getPosition().pos;
                        for (float v : p)
                            if (!std::isfinite(v) || std::abs(double(v)) >= double(INT64_MAX) / PositionScale)
                                return ProviderResult::ContentMappingFailed;
                        if (Position3(std::llround(double(p[0]) * PositionScale), std::llround(double(p[1]) * PositionScale),
                                std::llround(double(p[2]) * PositionScale)) != baseline.position)
                            return ProviderResult::ContentMappingFailed;
                    }
                }
                else
                    return ProviderResult::ContentMappingFailed;
                if (ptr.isEmpty())
                    continue;
                if (ptr.getType() == ESM::Container::sRecordId)
                {
                    if (baseline.lockLevel) ptr.getCellRef().lock(baseline.lockLevel);
                    else { ptr.getCellRef().setLockLevel(0); ptr.getCellRef().setLocked(false); }
                }
                else if (baseline.lockLevel != 0)
                    return ProviderResult::ContentMappingFailed;
                auto& store = ptr.getClass().getContainerStore(ptr);
                // Content-defined corpses and the selected native NPC may own
                // loot. A live local actor must not become a loot container.
                if (ptr.getClass().isActor() && !nativeRemotes.contains(baseline.container.value())
                    && !ptr.getClass().getCreatureStats(ptr).isDead())
                    return ProviderResult::PresentationFailed;
                if (!baseline.equipment.empty() && !ptr.getClass().hasInventoryStore(ptr))
                    return ProviderResult::ContentMappingFailed;
                store.clearAuthoritative(world->getLocalScripts());
                std::erase_if(observedInventoryStacks,
                    [&](const auto& value) { return value.second.container == baseline.container; });
                for (const auto& stack : baseline.stacks)
                {
                    auto local = materializeItem(stack,
                        [&](const MWWorld::Ptr& item) {
                            if (!(baseline.container.value() & MWWorld::PlacedRefTag))
                                return *store.add(item, static_cast<int>(stack.count), false);
                            return *store.addAuthoritative(item, static_cast<int>(stack.count),
                                *MWBase::Environment::get().getWorldModel());
                        });
                    if (!local)
                        return ProviderResult::ContentMappingFailed;
                    const auto [stored, inserted] = observedInventoryStacks.emplace(stack.stackId,
                        ObservedInventoryStack{
                            stack, *local, baseline.container, false, baseline.revision, std::nullopt });
                    if (!inserted || std::ranges::any_of(observedInventoryStacks, [&](const auto& value) {
                            return value.first != stored->first && value.second.ptr == stored->second.ptr;
                        }))
                        return ProviderResult::ContentMappingFailed;
                }
                if (ptr.getClass().hasInventoryStore(ptr))
                {
                    auto& inventory = ptr.getClass().getInventoryStore(ptr);
                    std::vector<std::pair<int, MWWorld::Ptr>> slots;
                    for (const auto& binding : baseline.equipment)
                    {
                        const auto stored = observedInventoryStacks.find(binding.stackId);
                        if (stored == observedInventoryStacks.end() || stored->second.container != baseline.container)
                            return ProviderResult::ContentMappingFailed;
                        slots.emplace_back(static_cast<int>(binding.slot), stored->second.ptr);
                    }
                    inventory.applyAuthoritativeEquipment(slots, MWBase::Environment::get().getESMStore());
                }
                // Authoritative store installation bypasses stock mutation
                // callbacks; an already-open loot window still needs a refresh.
                MWBase::Environment::get().getWindowManager()->inventoryUpdated(ptr);
                observedContainerRevisions.insert_or_assign(baseline.container, baseline.revision);
                observedContainerContacts.insert_or_assign(baseline.container, baseline.contactRevision);
            }
            for (const auto& [id, revision] : observedContainerRevisions)
            {
                (void)revision;
                if (desiredContainers.contains(id)) continue;
                const auto remote = nativeRemotes.find(id.value());
                if (remote == nativeRemotes.end()) continue;
                if (!remote->second.source.isEmpty()) world->enable(remote->second.source);
                nativeRemotes.erase(remote);
            }
            std::erase_if(observedContainerRevisions,
                [&](const auto& value) { return !desiredContainers.contains(value.first); });
            std::erase_if(observedContainerContacts,
                [&](const auto& value) { return !desiredContainers.contains(value.first); });
            std::erase_if(observedInventoryStacks, [&](const auto& value) {
                return value.second.container && !desiredContainers.contains(*value.second.container);
            });

            const auto sameGround = [](const auto& left, const auto& right) {
                return left.cell == right.cell && left.items == right.items && left.nativePlacements == right.nativePlacements
                    && left.presentation == right.presentation && left.nativeWorld == right.nativeWorld
                    && left.actorSpawns == right.actorSpawns;
            };
            if (!presentedGroundBaseline || !sameGround(*presentedGroundBaseline, groundItems)
                || !std::ranges::equal(presentedGroundBaseline->neighbors, groundItems.neighbors, sameGround))
            {
                for (const auto& [stack, ptr] : presentedGroundItems)
                {
                    (void)stack;
                    if (!ptr.isEmpty())
                    {
                        MWBase::Environment::get().getWorldScene()->setCommittedGroundCollision(ptr, false);
                        world->deleteObject(ptr);
                    }
                }
                presentedGroundItems.clear();
                std::erase_if(observedInventoryStacks, [](const auto& value) { return value.second.ground; });
                std::vector<const ReliableGroundItemBaseline*> areas{&groundItems};
                for (const auto& neighbor : groundItems.neighbors) areas.push_back(&neighbor);
                for (const auto* area : areas)
                {
                    auto* cell = resolveCell(area->cell, *mapping);
                    if (!cell)
                        return ProviderResult::ContentMappingFailed;
                    // The complete bound placement domain suppresses original content
                    // references on initial entry, reconnect and restart, even if empty.
                    std::vector<MWWorld::Ptr> originals;
                    cell->forEach([&](const MWWorld::Ptr& ptr) {
                        if (!MWWorld::ContainerStore::isStorableType(ptr.getType())) return true;
                        const auto placed = MWWorld::placedRefId(ptr.getCellRef().getRefNum(), world->getContentFiles());
                        if (placed && std::ranges::binary_search(area->nativePlacements, *placed))
                            originals.push_back(ptr);
                        return true;
                    });
                    for (const auto& ptr : originals) world->deleteObject(ptr);
                    std::vector<MWWorld::Ptr> chargenDisabled;
                    cell->forEach([&](const MWWorld::Ptr& ptr) {
                        if (ptr.getRefData().isEnabled()
                            && ptr.getClass().getScript(ptr) == ESM::RefId::stringRefId("CharGenDisable"))
                            chargenDisabled.push_back(ptr);
                        return true;
                    });
                    for (const auto& ptr : chargenDisabled) world->disable(ptr);
                    for (const auto& member : area->items)
                    {
                        ESM::Position position{};
                        const auto visual = std::ranges::find(area->presentation, member.stack.stackId,
                            &GroundItemPresentation::stack);
                        if (visual != area->presentation.end())
                            std::copy(visual->rotation.begin(), visual->rotation.end(), position.rot);
                        position.pos[0] = static_cast<float>(member.position.x()) / static_cast<float>(PositionScale);
                        position.pos[1] = static_cast<float>(member.position.y()) / static_cast<float>(PositionScale);
                        position.pos[2] = static_cast<float>(member.position.z()) / static_cast<float>(PositionScale);
                        auto local = materializeItem(
                            member.stack, [&](const MWWorld::Ptr& ptr) {
                                if (visual != area->presentation.end()) ptr.getCellRef().setScale(visual->scale);
                                return world->placeObject(ptr, cell, position);
                            });
                        if (!local)
                            return ProviderResult::ContentMappingFailed;
                        auto ptr = *local;
                        MWBase::Environment::get().getWorldScene()->setCommittedGroundCollision(ptr, true);
                        presentedGroundItems.emplace(member.stack.stackId, ptr);
                        if (!observedInventoryStacks
                                .emplace(member.stack.stackId,
                                    ObservedInventoryStack{
                                        member.stack, ptr, std::nullopt, true, std::nullopt, member.revision })
                                .second)
                            return ProviderResult::PresentationFailed;
                    }
                }
                presentedGroundBaseline = groundItems;
            }
            observedInventoryCanonicalRevision = groundItems.header.canonicalRevision;
            return ProviderResult::Accepted;
        }

        ProviderResult applyNativeDoors(const ReliableGroundItemBaseline& groundItems)
        {
            auto world = MWBase::Environment::get().getWorld();
            auto nextDoors = groundItems.doors;
            for (const auto& neighbor : groundItems.neighbors) nextDoors.insert(nextDoors.end(), neighbor.doors.begin(), neighbor.doors.end());
            if (groundItems.door) nextDoors.push_back(*groundItems.door);
            if (std::ranges::any_of(nativeDoors, [&](const auto& entry) {
                    return std::ranges::none_of(nextDoors, [&](const auto& next) { return next.placement == entry.first; });
                })) world->clearDoorAuthority();
            std::map<uint64_t, NativeDoorSnapshot> installedDoors;
            for (const auto& next : nextDoors)
            {
                const auto prior = nativeDoors.find(next.placement);
                const NativeDoorSnapshot* nativeDoor = prior == nativeDoors.end() ? nullptr : &prior->second;
                const auto ref = MWWorld::localPlacedRef(next.placement, world->getContentFiles());
                const auto ptr = ref ? findActiveDoor(ref->mIndex, ref->mContentFile) : MWWorld::Ptr{};
                if (ptr.isEmpty()) return ProviderResult::ContentMappingFailed;
                const float closed = ptr.getCellRef().getPosition().rot[2];
                const float opened = MWWorld::doorMotion(MWWorld::DoorState::Opening, closed, closed, 1).mTargetAngle;
                if (next.angle < closed || next.angle > opened) return ProviderResult::ContentMappingFailed;
                // Cancel the stock local scheduler before installing the exact
                // committed angle. Local collision never chooses a door position.
                if (!world->applyDoorAngle(ptr, next.angle)) return ProviderResult::PresentationFailed;
                if (next.lockLevel) ptr.getCellRef().lock(next.lockLevel);
                else ptr.getCellRef().unlock();
                auto sounds = MWBase::Environment::get().getSoundManager();
                const auto* base = ptr.get<ESM::Door>()->mBase;
                if (sounds && nativeDoor && next.motion != nativeDoor->motion && next.direction)
                {
                    const bool opening = next.direction == 1;
                    const auto play = opening ? base->mOpenSound : base->mCloseSound;
                    const auto fade = opening ? base->mCloseSound : base->mOpenSound;
                    if (!fade.empty()) sounds->fadeOutSound3D(ptr, fade, .5f);
                    if (!play.empty()) sounds->playSound3D(ptr, play, 1.f, 1.f,
                        MWSound::Type::Sfx, MWSound::PlayMode::Normal,
                        MWWorld::doorSoundOffset(static_cast<MWWorld::DoorState>(next.direction), closed, next.angle));
                }
                if (sounds && next.blocked)
                {
                    const auto sound = next.direction == 1 ? base->mOpenSound : base->mCloseSound;
                    if (!sound.empty()) sounds->stopSound3D(ptr, sound);
                }
                installedDoors.emplace(next.placement, next);
            }
            nativeDoors.swap(installedDoors);
            return ProviderResult::Accepted;
        }

        std::optional<InventoryTransactionCapture> inventoryTransfer(
            MWGui::ItemModel& source, const MWWorld::Ptr& item, std::size_t count, MWGui::ItemModel& target) const
        {
            if (!observedPlayerInventoryRevision || count == 0 || count > MaximumTransferCount)
                return std::nullopt;
            const auto* stack = observedStack(item);
            if (!stack || count > stack->stack.count)
                return std::nullopt;
            InventoryTransactionCapture result{ .prototypeId = stack->stack.prototypeId,
                .stackId = stack->stack.stackId,
                .count = static_cast<std::uint32_t>(count),
                .expectedInventoryRevision = *observedPlayerInventoryRevision,
                .interactionOrigin = playerOrigin() };
            const auto player = MWBase::Environment::get().getWorld()->getPlayerPtr();
            // The visible inventory uses TradeItemModel/SortFilterItemModel
            // proxies. Ask the model for its owner instead of requiring its leaf type.
            const bool sourcePlayer = source.usesContainer(player) && !stack->container && !stack->ground;
            const bool targetPlayer = target.usesContainer(player);
            if (stack->container && targetPlayer)
            {
                result.kind = InventoryTransactionKind::TakeFromContainer;
                result.containerId = stack->container;
                result.expectedContainerRevision = stack->containerRevision;
                return result;
            }
            if (MWWorld::requiresQuestItemAcquisition(
                    MWWorld::inventoryItemRecord(*MWBase::Environment::get().getESMStore(), item.getCellRef().getRefId())))
                return std::nullopt;
            if (sourcePlayer)
            {
                // Corpse windows use InventoryItemModel for NPCs and armed
                // creatures, and ContainerItemModel for other creatures/chests.
                // Quick transfer supplies the view's SortFilterItemModel proxy.
                auto& targetModel = target.getTransferTarget();
                MWWorld::Ptr targetOwner;
                if (auto* containerModel = dynamic_cast<MWGui::ContainerItemModel*>(&targetModel))
                    targetOwner = containerModel->primarySource();
                else if (auto* inventoryModel = dynamic_cast<MWGui::InventoryItemModel*>(&targetModel))
                    targetOwner = inventoryModel->actor();
                if (!targetOwner.isEmpty())
                {
                    const auto id = containerId(targetOwner);
                    const auto revision = id ? observedContainerRevisions.find(*id) : observedContainerRevisions.end();
                    if (!id || revision == observedContainerRevisions.end())
                        return std::nullopt;
                    result.kind = InventoryTransactionKind::PutIntoContainer;
                    result.containerId = *id;
                    result.expectedContainerRevision = revision->second;
                    return result;
                }
                if (auto* drop = dynamic_cast<MWGui::WorldItemModel*>(&targetModel))
                {
                    result.kind = InventoryTransactionKind::DropItem;
                    const auto& camera = MWBase::Environment::get().getWorld()->getRenderingManager()->getSceneCamera();
                    auto& placement = result.placement.emplace();
                    std::copy_n(camera.getViewMatrix().ptr(), 16, placement.view.begin());
                    std::copy_n(camera.getProjectionMatrix().ptr(), 16, placement.projection.begin());
                    placement.cursorX = drop->cursorX();
                    placement.cursorY = drop->cursorY();
                    if (!validDropPlacementView(placement)) return std::nullopt;
                    return result;
                }
            }
            return std::nullopt;
        }

        std::optional<InventoryTransactionCapture> inventoryUse(const MWWorld::Ptr& item) const
        {
            if (!observedPlayerInventoryRevision)
                return std::nullopt;
            const auto* stack = observedStack(item);
            if (!stack || stack->container || stack->ground)
                return std::nullopt;
            InventoryTransactionCapture result{ .prototypeId = stack->stack.prototypeId,
                .stackId = stack->stack.stackId,
                .count = 1,
                .expectedInventoryRevision = *observedPlayerInventoryRevision,
                .interactionOrigin = playerOrigin() };
            const auto playerPtr = MWBase::Environment::get().getWorld()->getPlayerPtr();
            auto& inventory = playerPtr.getClass().getInventoryStore(playerPtr);
            for (int slot = 0; slot < MWWorld::InventoryStore::Slots; ++slot)
            {
                const auto equipped = inventory.getSlot(slot);
                if (equipped != inventory.end() && *equipped == item)
                {
                    result.kind = InventoryTransactionKind::UnequipItem;
                    result.slot = static_cast<EquipmentSlot>(slot);
                    return result;
                }
            }
            const auto slots = item.getClass().getEquipmentSlots(item).first;
            if (slots.empty() || slots.front() < 0 || slots.front() >= MWWorld::InventoryStore::Slots)
                return std::nullopt;
            int selectedSlot = slots.front();
            for (const int slot : slots)
            {
                if (slot < 0 || slot >= MWWorld::InventoryStore::Slots)
                    return std::nullopt;
                if (inventory.getSlot(slot) == inventory.end())
                {
                    selectedSlot = slot;
                    break;
                }
            }
            result.kind = InventoryTransactionKind::EquipItem;
            result.slot = static_cast<EquipmentSlot>(selectedSlot);
            return result;
        }

        std::optional<InventoryTransactionCapture> inventoryPickup(const MWWorld::Ptr& item) const
        {
            if (!observedPlayerInventoryRevision)
                return std::nullopt;
            const auto* stack = observedStack(item);
            if (!stack || !stack->ground || !stack->worldItemRevision)
                return std::nullopt;
            return InventoryTransactionCapture{ .kind = InventoryTransactionKind::PickupItem,
                .prototypeId = stack->stack.prototypeId,
                .stackId = stack->stack.stackId,
                .count = stack->stack.count,
                .expectedInventoryRevision = *observedPlayerInventoryRevision,
                .interactionOrigin = playerOrigin(),
                .expectedWorldItemRevision = stack->worldItemRevision };
        }

        ProviderResult applyInteractiveObjects(
            const ReliableInteractiveObjectInterestBaseline& baseline, MonotonicInstant receivedAt)
        {
            (void)receivedAt;
            if (!mapping)
                return ProviderResult::ContentMappingFailed;
            const auto& content = *mapping;
            auto world = MWBase::Environment::get().getWorld();
            auto soundManager = MWBase::Environment::get().getSoundManager();

            for (const auto& member : baseline.members())
            {
                std::uint32_t refNumIndex = 0;
                std::int32_t refNumContentFile = -1;
                const auto it = std::ranges::lower_bound(
                    content.interactiveObjects, member.objectId, {}, &DesktopInteractiveObjectMapping::id);
                if (it != content.interactiveObjects.end() && it->id == member.objectId)
                {
                    refNumIndex = it->refNumIndex;
                    refNumContentFile = it->refNumContentFile;
                }
                else
                {
                    if (member.objectId.value() > std::numeric_limits<std::uint32_t>::max())
                        return ProviderResult::ContentMappingFailed;
                    refNumIndex = static_cast<std::uint32_t>(member.objectId.value());
                }

                auto doorPtr = findActiveDoor(refNumIndex, refNumContentFile);
                if (doorPtr.isEmpty())
                    continue;
                if (const auto placed = MWWorld::placedRefId(doorPtr.getCellRef().getRefNum(), world->getContentFiles());
                    placed && nativeDoors.contains(*placed))
                    continue;
                const bool teleportDoor = doorPtr.getCellRef().getTeleport();
                if (teleportDoor && member.doorState != TES3MP::DoorState::Closed)
                    return ProviderResult::ContentMappingFailed;

                auto found = observedDoors.find(member.objectId);
                if (found != observedDoors.end())
                {
                    if (member.revision < found->second.lastRevision)
                        return ProviderResult::PresentationFailed;
                    if (member.revision == found->second.lastRevision
                        && (member.doorState != found->second.lastDoorState
                            || member.lockState != found->second.lastLockState
                            || member.trapState != found->second.lastTrapState))
                        return ProviderResult::PresentationFailed;
                }

                if (member.lockState == TES3MP::LockState::Locked)
                    doorPtr.getCellRef().lock(100);
                else
                    doorPtr.getCellRef().unlock();

                if (member.trapState == TES3MP::TrapState::Disarmed)
                    doorPtr.getCellRef().setTrap(ESM::RefId());

                const float minRot = doorPtr.getCellRef().getPosition().rot[2];
                const float maxRot = minRot + static_cast<float>(std::numbers::pi / 2.0);

                if (found == observedDoors.end())
                {
                    if (!teleportDoor)
                    {
                        auto newRot = doorPtr.getRefData().getPosition().asRotationVec3();
                        newRot.z() = (member.doorState == TES3MP::DoorState::Open) ? maxRot : minRot;
                        world->activateDoor(doorPtr, MWWorld::DoorState::Idle);
                        world->rotateObject(doorPtr, newRot, MWBase::RotationFlag_none);
                        doorPtr.getClass().setDoorState(doorPtr, MWWorld::DoorState::Idle);
                    }

                    observedDoors.emplace(member.objectId,
                        ObservedDoorPresentation{
                            member.doorState, member.lockState, member.trapState, member.revision });
                }
                else
                {
                    if (!teleportDoor && member.doorState != found->second.lastDoorState)
                    {
                        const auto* ref = doorPtr.get<ESM::Door>()->mBase;
                        if (member.doorState == TES3MP::DoorState::Open)
                        {
                            world->activateDoor(doorPtr, MWWorld::DoorState::Opening);
                            if (ref && !ref->mOpenSound.empty() && soundManager)
                                soundManager->playSound3D(doorPtr, ref->mOpenSound, 1.0f, 1.0f);
                        }
                        else
                        {
                            world->activateDoor(doorPtr, MWWorld::DoorState::Closing);
                            if (ref && !ref->mCloseSound.empty() && soundManager)
                                soundManager->playSound3D(doorPtr, ref->mCloseSound, 1.0f, 1.0f);
                        }
                    }
                    found->second.lastDoorState = member.doorState;
                    found->second.lastLockState = member.lockState;
                    found->second.lastTrapState = member.trapState;
                    found->second.lastRevision = member.revision;
                }
            }
            return ProviderResult::Accepted;
        }

        std::optional<ObjectRevision> observedObjectRevision(InteractiveObjectId id) const noexcept
        {
            if (const auto door = nativeDoors.find(id.value()); door != nativeDoors.end()) return ObjectRevision::fromValue(door->second.motion);
            if (presentedGroundBaseline)
            {
                if (std::ranges::find(presentedGroundBaseline->teleportDoors, id.value())
                    != presentedGroundBaseline->teleportDoors.end())
                    return ObjectRevision::initial();
                for (const auto& neighbor : presentedGroundBaseline->neighbors)
                    if (std::ranges::find(neighbor.teleportDoors, id.value()) != neighbor.teleportDoors.end())
                        return ObjectRevision::initial();
            }
            const auto found = observedDoors.find(id);
            return found != observedDoors.end() ? std::optional(found->second.lastRevision) : std::nullopt;
        }
    };

    DesktopPresentation::DesktopPresentation(RemoteMotionMetricSink& metrics)
        : mImpl(std::make_unique<Impl>(metrics))
    {
    }

    std::optional<uint64_t> DesktopPresentation::playerPhysicsCorrection() const
    { return mImpl->playerPhysicsCorrection; }

    std::optional<std::array<float, 3>> DesktopPresentation::renderedPlayerPosition(PlayerId player) const
    {
        for (const auto& [entity, remote] : mImpl->remotes)
            if (remote.actor && remote.lastObserved && remote.lastObserved->playerId() == player
                && remote.actor->ptr().getRefData().getBaseNode())
            {
                const auto& position = remote.actor->ptr().getRefData().getPosition();
                return std::array{position.pos[0], position.pos[1], position.pos[2]};
            }
        return std::nullopt;
    }

    std::vector<DesktopPresentation::ActorPoseEvidence> DesktopPresentation::actorPoseEvidence() const
    { return mImpl ? mImpl->poseEvidence : std::vector<ActorPoseEvidence>{}; }

    std::vector<DesktopPresentation::ProjectilePoseEvidence> DesktopPresentation::projectilePoseEvidence() const
    { return mImpl ? mImpl->projectileEvidence : std::vector<ProjectilePoseEvidence>{}; }

    std::vector<DesktopPresentation::MagicProjectilePoseEvidence> DesktopPresentation::magicProjectilePoseEvidence() const
    { return mImpl ? mImpl->magicProjectileEvidence : std::vector<MagicProjectilePoseEvidence>{}; }

    std::vector<NativeActorMotion> DesktopPresentation::nativeActorPresentation() const
    {
        std::vector<NativeActorMotion> result;
        for (const auto& [id, remote] : mImpl->nativeRemotes)
        {
            if (!remote.actor->ptr().getRefData().getBaseNode()) continue;
            const auto& position=remote.actor->ptr().getRefData().getPosition();
            result.push_back({id,remote.tick,{position.pos[0],position.pos[1],position.pos[2]}, {},position.rot[2]});
        }
        return result;
    }

    DesktopPresentation::~DesktopPresentation() = default;

    std::optional<bool> DesktopPresentation::nativeDoorObstruction(const NativeDoorSnapshot& door) const noexcept
    try
    {
        const auto found = mImpl->nativeDoors.find(door.placement);
        if (found == mImpl->nativeDoors.end() || found->second != door || !door.direction) return {};
        auto world = MWBase::Environment::get().getWorld();
        if (!world) return {};
        const auto ref = MWWorld::localPlacedRef(door.placement, world->getContentFiles());
        const auto ptr = ref ? Impl::findActiveDoor(ref->mIndex, ref->mContentFile) : MWWorld::Ptr{};
        if (ptr.isEmpty()) return {};
        return world->doorBlockedByPlayer(ptr, static_cast<MWWorld::DoorState>(door.direction), door.stepSeconds);
    }
    catch (...) { return {}; }

    void DesktopPresentation::configure(DesktopContentMapping mapping)
    {
        mImpl->mapping = std::move(mapping);
    }

    ProviderResult DesktopPresentation::setPlayerAppearances(bool characterBodies,
        std::span<const PublicPlayerAppearance> appearances) noexcept
    {
        try { return mImpl->setPlayerAppearances(characterBodies, appearances); }
        catch (...) { return ProviderResult::ContentMappingFailed; }
    }

    void DesktopPresentation::setPendingControlReplaySubsteps(std::uint8_t substeps) noexcept
    {
        mImpl->pendingControlReplaySubsteps = substeps;
    }

    ProviderResult DesktopPresentation::applyAuthoritative(const LatestWinsSnapshot& snapshot,
        std::span<const ObservedPlayer> observedPlayers, bool allowLocalCellCorrection, MonotonicInstant receivedAt,
        const std::optional<LocalLocomotionReconciliation>& localReconciliation) noexcept
    {
        try
        {
            const auto result
                = mImpl->apply(snapshot, observedPlayers, allowLocalCellCorrection, receivedAt, localReconciliation);
            if (result != ProviderResult::Accepted)
            {
                Log(Debug::Error) << "TES3MP authoritative presentation rejected: " << int(result);
                mImpl->clear();
            }
            return result;
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "TES3MP authoritative presentation exception: " << error.what();
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::advance(MonotonicInstant now) noexcept
    {
        try
        {
            const auto result = mImpl->advance(now);
            if (result != ProviderResult::Accepted)
            {
                Log(Debug::Error) << "TES3MP presentation advance rejected: " << int(result);
                mImpl->clear();
            }
            return result;
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "TES3MP presentation advance exception: " << error.what();
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::applyActors(const LatestWinsActorSnapshot& snapshot,
        std::span<const ActorInterestMember> observedActors, MonotonicInstant receivedAt) noexcept
    {
        try
        {
            const auto result = mImpl->applyActors(snapshot, observedActors, receivedAt);
            if (result != ProviderResult::Accepted)
            {
                Log(Debug::Error) << "TES3MP actor presentation rejected: " << int(result);
                mImpl->clear();
            }
            return result;
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "TES3MP actor presentation exception: " << error.what();
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::applyInteractiveObjects(
        const ReliableInteractiveObjectInterestBaseline& baseline, MonotonicInstant receivedAt) noexcept
    {
        try
        {
            const auto result = mImpl->applyInteractiveObjects(baseline, receivedAt);
            if (result != ProviderResult::Accepted)
                mImpl->clear();
            return result;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    std::optional<ObjectRevision> DesktopPresentation::observedObjectRevision(InteractiveObjectId id) const noexcept
    {
        return mImpl->observedObjectRevision(id);
    }

    ProviderResult DesktopPresentation::applyNativeDoors(
        const ReliableGroundItemBaseline& groundItems, MonotonicInstant) noexcept
    {
        try
        {
            const auto result = mImpl->applyNativeDoors(groundItems);
            if (result != ProviderResult::Accepted)
            {
                Log(Debug::Error) << "TES3MP native door presentation rejected: " << int(result);
                mImpl->clear();
            }
            return result;
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "TES3MP native door presentation exception: " << error.what();
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::applyPublicEquipment(const LatestWinsEquipmentSnapshot& equipment,
        MonotonicInstant receivedAt) noexcept
    {
        try
        {
            const auto result = mImpl->applyPublicEquipment(equipment, receivedAt);
            if (result != ProviderResult::Accepted)
            {
                Log(Debug::Error) << "TES3MP public equipment presentation rejected: " << int(result);
                mImpl->clear();
            }
            return result;
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "TES3MP public equipment presentation exception: " << error.what();
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::applyCharacterProfile(const CharacterProfile& profile, MonotonicInstant) noexcept
    {
        try
        {
            const auto result = mImpl->applyCharacterProfile(profile);
            if (result != ProviderResult::Accepted) mImpl->clear();
            return result;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::applyInventory(const ReliablePlayerInventoryBaseline& player,
        std::span<const ReliableContainerInventoryBaseline> containers, const ReliableGroundItemBaseline& groundItems,
        const LatestWinsEquipmentSnapshot& equipment, MonotonicInstant receivedAt) noexcept
    {
        try
        {
            const auto result = mImpl->applyInventory(player, containers, groundItems, equipment, receivedAt);
            if (result != ProviderResult::Accepted)
            {
                Log(Debug::Error) << "TES3MP inventory presentation rejected: " << int(result);
                mImpl->clear();
            }
            return result;
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "TES3MP inventory presentation exception: " << error.what();
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::applyCombat(const LatestWinsCombatSnapshot& snapshot,
        std::span<const ReliableCombatEventBatch> events, MonotonicInstant receivedAt) noexcept
    {
        (void)receivedAt;
        try
        {
            const auto result = mImpl->applyCombat(snapshot, events);
            if (result != ProviderResult::Accepted)
            {
                Log(Debug::Error) << "TES3MP combat presentation rejected: " << int(result);
                mImpl->clear();
            }
            return result;
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "TES3MP combat presentation exception: " << error.what();
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
        catch (...)
        {
            Log(Debug::Error) << "TES3MP combat presentation: unknown exception";
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::applyQuestJournal(const QuestJournalCatalog& catalog,
        const CanonicalPlayerQuestJournalState& state, MonotonicInstant receivedAt) noexcept
    {
        (void)receivedAt;
        try
        {
            return mImpl->applyQuestJournal(catalog, state);
        }
        catch (...)
        {
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::applyWeather(
        std::span<const WeatherRegionSnapshot> regions, ServerTick serverTick, MonotonicInstant receivedAt) noexcept
    {
        (void)receivedAt;
        try
        {
            const auto result = mImpl->applyWeather(regions, serverTick);
            if (result != ProviderResult::Accepted)
                mImpl->clear();
            return result;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    ProviderResult DesktopPresentation::applyWorldTime(
        const ReliableWorldTimeState& state, MonotonicInstant receivedAt) noexcept
    {
        (void)receivedAt;
        try
        {
            const auto result = mImpl->applyWorldTime(state);
            if (result != ProviderResult::Accepted)
                mImpl->clear();
            return result;
        }
        catch (...)
        {
            mImpl->clear();
            return ProviderResult::PresentationFailed;
        }
    }

    std::optional<std::pair<uint64_t, uint64_t>> DesktopPresentation::dialogueSpeaker(
        const MWWorld::Ptr& actor) const noexcept
    try
    {
        if (!mImpl || !mImpl->combatSnapshot)
            return {};
        const auto found = std::ranges::find_if(mImpl->nativeRemotes, [&](const auto& v) {
            return v.second.actor && (v.second.actor->ptr() == actor || v.second.source == actor);
        });
        if (found == mImpl->nativeRemotes.end())
            return {};
        for (const auto& body : mImpl->combatSnapshot->presentation())
            if (body.kind == 2 && body.id == found->first && !body.dead)
                return std::pair{ body.id, body.life };
        return {};
    }
    catch (...)
    {
        return {};
    }
    ProviderResult DesktopPresentation::applyPersonalDialogue(
        const ReliablePersonalDialogue& view, MonotonicInstant) noexcept
    try
    {
        MWBase::Environment::get().getJournal()->installPersonalJournal(view, *MWBase::Environment::get().getESMStore());
        MWBase::Environment::get().getDialogueManager()->presentPersonalDialogue(view);
        for (const auto& message : view.messages)
            MWBase::Environment::get().getWindowManager()->messageBox(message);
        return ProviderResult::Accepted;
    }
    catch (...)
    {
        return ProviderResult::PresentationFailed;
    }

    ProviderResult DesktopPresentation::applyAmbient(const ReliableAmbientBatch& batch, MonotonicInstant) noexcept
    {
        try
        {
            if (!mImpl || !validAmbientBatch(batch)) return ProviderResult::PresentationFailed;
            auto window = MWBase::Environment::get().getWindowManager();
            for (const auto& message : batch.messages) window->messageBox(message);
            return ProviderResult::Accepted;
        }
        catch (...) { return ProviderResult::PresentationFailed; }
    }

    void DesktopPresentation::appendMeleeTargets(std::vector<MWWorld::Ptr>& targets) const
    {
        mImpl->appendMeleeTargets(targets);
    }

    bool DesktopPresentation::activateReplicatedNpc(
        const MWWorld::Ptr& target, const MWWorld::Ptr& player) const noexcept
    {
        try { return mImpl->activateReplicatedNpc(target, player); }
        catch (...)
        {
            const auto* node = target.isEmpty() ? nullptr : target.getRefData().getBaseNode();
            return node && (node->getNodeMask() & MWRender::Mask_ReplicatedActor);
        }
    }

    MWWorld::Ptr DesktopPresentation::replicatedCombatTarget(uint8_t kind, uint64_t id) const
    {
        if (kind == 1)
            for (const auto& [entity, remote] : mImpl->remotes)
                if (remote.actor && remote.lastObserved && remote.lastObserved->playerId().value() == id)
                    return remote.actor->ptr();
        if (kind == 2)
        {
            if (const auto native = mImpl->nativeRemotes.find(id); native != mImpl->nativeRemotes.end() && native->second.actor)
                return native->second.actor->ptr();
            for (const auto& [entity, remote] : mImpl->actorRemotes)
                if (remote.actor && remote.lastObserved && remote.lastObserved->actorId().value() == id)
                    return remote.actor->ptr();
        }
        return {};
    }

    std::optional<MeleeAttackCapture> DesktopPresentation::captureMeleeAttack(
        const MWWorld::Ptr& victim, float attackStrength, int attackType) const noexcept
    {
        try
        {
            return mImpl->captureMeleeAttack(victim, attackStrength, attackType);
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    std::optional<MeleeAttackCapture> DesktopPresentation::captureRangedAttack(float attackStrength) const noexcept
    {
        try { return mImpl->captureRangedAttack(attackStrength); }
        catch (...) { return std::nullopt; }
    }

    void DesktopPresentation::predictMagicCast(const ESM::RefId& source) const
    { mImpl->predictedMagicSource = source.serializeText(); }

    std::optional<MagicUseCapture> DesktopPresentation::captureMagicUse(
        const ESM::RefId& spell, const MWWorld::Ptr& item, const MWWorld::Ptr& target) const noexcept
    {
        try
        {
            return mImpl->captureMagicUse(spell, item, target);
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    std::optional<ObjectInteractionCapture> DesktopPresentation::captureSecurityAttempt(
        const MWWorld::Ptr& target, const MWWorld::Ptr& tool, bool disarm) const noexcept
    {
        try
        {
            return mImpl->captureSecurityAttempt(target, tool, disarm);
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    std::optional<InventoryTransactionCapture> DesktopPresentation::inventoryTransfer(
        MWGui::ItemModel& source, const MWWorld::Ptr& item, std::size_t count, MWGui::ItemModel& target) const noexcept
    {
        try
        {
            return mImpl->inventoryTransfer(source, item, count, target);
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    std::optional<InventoryTransactionCapture> DesktopPresentation::inventoryUse(
        const MWWorld::Ptr& item) const noexcept
    {
        try
        {
            return mImpl->inventoryUse(item);
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    std::optional<InventoryTransactionCapture> DesktopPresentation::inventoryPickup(
        const MWWorld::Ptr& item) const noexcept
    {
        try
        {
            return mImpl->inventoryPickup(item);
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    bool DesktopPresentation::observesInventoryItem(const MWWorld::Ptr& item) const noexcept
    {
        try
        {
            return mImpl->observedStack(item) != nullptr;
        }
        catch (...)
        {
            return false;
        }
    }

    bool DesktopPresentation::observesInventoryContainer(const MWWorld::Ptr& container) const noexcept
    {
        try
        {
            const auto id = mImpl->containerId(container);
            return id && mImpl->observedContainerRevisions.contains(*id);
        }
        catch (...) { return false; }
    }

    std::vector<PublicPlayerAppearance> DesktopPresentation::renderedPlayerAppearances() const
    {
        std::vector<PublicPlayerAppearance> result;
        for (const auto& [entity, remote] : mImpl->remotes)
        {
            if (!remote.lastObserved || !remote.appearance) continue;
            const auto* body = remote.actor->ptr().get<ESM::NPC>()->mBase;
            result.push_back({remote.lastObserved->playerId(), {
                RaceRecordId::fromValue(characterRecordId(body->mRace.getRefIdString()).value()).value(),
                HeadRecordId::fromValue(characterRecordId(body->mHead.getRefIdString()).value()).value(),
                HairRecordId::fromValue(characterRecordId(body->mHair.getRefIdString()).value()).value(),
                body->isMale() ? CharacterSex::Male : CharacterSex::Female}});
        }
        std::ranges::sort(result, {}, &PublicPlayerAppearance::player);
        return result;
    }

    std::vector<std::pair<PlayerId, std::vector<std::uint64_t>>> DesktopPresentation::renderedPlayerEquipment() const
    {
        std::vector<std::pair<PlayerId, std::vector<std::uint64_t>>> result;
        for (const auto& [entity, remote] : mImpl->remotes)
        {
            if (!remote.lastObserved) continue;
            std::vector<std::uint64_t> equipped;
            // Replicated actors assemble meshes directly, without a gameplay
            // InventoryStore. These slots update only after successful assembly.
            if (remote.authoritativeEquipment)
                for (const auto& slot : remote.equipment)
                    if (slot) equipped.push_back(slot->value());
            std::ranges::sort(equipped);
            result.emplace_back(remote.lastObserved->playerId(), std::move(equipped));
        }
        std::ranges::sort(result, {}, &decltype(result)::value_type::first);
        return result;
    }

    std::vector<DesktopPresentation::LocomotionEvidence> DesktopPresentation::renderedLocomotion() const
    {
        std::vector<LocomotionEvidence> result;
        const auto sample = [&](uint8_t kind, uint64_t id, const auto& actor) {
            const auto* animation = actor ? actor->animation() : nullptr;
            if (!animation) return;
            for (const auto group : {"idle", "sneakidle", "walkforward", "walkback", "walkleft", "walkright",
                    "runforward", "runback", "runleft", "runright", "sneakforward", "sneakback", "sneakleft", "sneakright", "jump"})
                if (animation->getInfo(group)) result.push_back({kind, id, group, animation->getCurrentTime(group)});
        };
        for (const auto& [entity, remote] : mImpl->remotes)
            if (remote.lastObserved) sample(1, remote.lastObserved->playerId().value(), remote.actor);
        for (const auto& [id, remote] : mImpl->nativeRemotes) sample(2, id, remote.actor);
        return result;
    }

    void DesktopPresentation::clear() noexcept
    {
        mImpl->clear();
        try { MWBase::Environment::get().getJournal()->selectPersonalJournal(0); } catch (...) {}
    }
}
