#include <tes3mp/combat_replication.hpp>
#include <tes3mp/protocol_frame.hpp>
#include "../protocol/generated/reliable_combat_event_batch_generated.h"

#include <array>
#include <cmath>
#include <limits>
#include <tuple>

namespace
{
    template <class T>
    T value(std::uint64_t raw)
    {
        return *T::fromValue(raw);
    }

    std::array<TES3MP::CombatSkillSnapshot, TES3MP::ReplicatedCombatSkillCount> skills()
    {
        std::array<TES3MP::CombatSkillSnapshot, TES3MP::ReplicatedCombatSkillCount> result{};
        for (std::size_t index = 0; index < result.size(); ++index)
            result[index] = { static_cast<TES3MP::ReplicatedCombatSkill>(index), 10.f + index, 0.1f };
        return result;
    }

    bool command_round_trips_and_is_bounded()
    {
        const TES3MP::ClientMeleeAttackCommand input{ value<TES3MP::SessionId>(1), TES3MP::SessionGeneration::initial(),
            TES3MP::CommandSequence::initial(), value<TES3MP::CommandId>(3), value<TES3MP::CanonicalRevision>(4),
            value<TES3MP::ActorId>(5), value<TES3MP::ServerTick>(6), TES3MP::CombatRevision::initial(),
            value<TES3MP::CombatRevision>(2), TES3MP::MeleeAttackType::Thrust, 0.75f };
        const auto bytes = TES3MP::encodeClientMeleeAttackCommand(input);
        const auto decoded = TES3MP::decodeClientMeleeAttackCommand(bytes);
        auto truncated = bytes;
        truncated.pop_back();
        auto empty = input;
        empty.targetActorId.reset();
        empty.expectedTargetRevision = TES3MP::CombatRevision::initial();
        empty.aimPoint = std::array{25.f, -80.f, 130.f};
        const auto decodedEmpty = TES3MP::decodeClientMeleeAttackCommand(TES3MP::encodeClientMeleeAttackCommand(empty));
        auto invalidAim = empty;
        invalidAim.aimPoint = std::array{std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f};
        auto pvp = input;
        pvp.targetActorId.reset();
        pvp.targetPlayerId = value<TES3MP::PlayerId>(9);
        const auto decodedPvp = TES3MP::decodeClientMeleeAttackCommand(TES3MP::encodeClientMeleeAttackCommand(pvp));
        auto dualTarget = input;
        dualTarget.targetPlayerId = value<TES3MP::PlayerId>(9);
        return std::get<TES3MP::ClientMeleeAttackCommand>(decoded) == input
            && std::get<TES3MP::ClientMeleeAttackCommand>(decodedEmpty) == empty
            && std::get<TES3MP::ClientMeleeAttackCommand>(decodedPvp) == pvp
            && std::holds_alternative<TES3MP::CombatReplicationDecodeError>(
                TES3MP::decodeClientMeleeAttackCommand(TES3MP::encodeClientMeleeAttackCommand(dualTarget)))
            && std::holds_alternative<TES3MP::CombatReplicationDecodeError>(
                TES3MP::decodeClientMeleeAttackCommand(TES3MP::encodeClientMeleeAttackCommand(invalidAim)))
            && std::holds_alternative<TES3MP::CombatReplicationDecodeError>(
                TES3MP::decodeClientMeleeAttackCommand(truncated));
    }

    bool magic_command_round_trips_and_is_bounded()
    {
        const TES3MP::ClientMagicUseCommand input{ value<TES3MP::SessionId>(1), TES3MP::SessionGeneration::initial(),
            TES3MP::CommandSequence::initial(), value<TES3MP::CommandId>(3), value<TES3MP::CanonicalRevision>(4),
            TES3MP::MagicUseSourceKind::EnchantedItem, 12, TES3MP::MagicUseTargetKind::Player, 7,
            value<TES3MP::ServerTick>(6), value<TES3MP::CombatRevision>(2), value<TES3MP::CombatRevision>(3),
            value<TES3MP::InventoryRevision>(4) };
        const auto bytes = TES3MP::encodeClientMagicUseCommand(input);
        const auto decoded = TES3MP::decodeClientMagicUseCommand(bytes);
        auto truncated = bytes;
        truncated.pop_back();
        auto invalidTarget = input;
        invalidTarget.targetKind = TES3MP::MagicUseTargetKind::Self;
        return std::get<TES3MP::ClientMagicUseCommand>(decoded) == input
            && std::holds_alternative<TES3MP::MagicUseDecodeError>(TES3MP::decodeClientMagicUseCommand(truncated))
            && std::get<TES3MP::MagicUseDecodeError>(
                   TES3MP::decodeClientMagicUseCommand(TES3MP::encodeClientMagicUseCommand(invalidTarget)))
                   .code
            == TES3MP::MagicUseDecodeErrorCode::InvalidTarget;
    }

    bool snapshots_and_events_round_trip()
    {
        const auto selfSkills = skills();
        const std::array actors{ TES3MP::ActorCombatSnapshot{
            value<TES3MP::ActorId>(2), value<TES3MP::CombatRevision>(3), 40.f, 50.f, 20.f, 30.f, 15.f, 25.f, false } };
        const std::array players{ TES3MP::PlayerCombatSnapshot{
            value<TES3MP::PlayerId>(8), value<TES3MP::CombatRevision>(4), 60.f, 80.f, 30.f, 90.f, 20.f, 40.f, false } };
        const std::array activeEffects{ TES3MP::ActiveMagicEffectSnapshot{ value<TES3MP::ActiveMagicEffectId>(3),
            value<TES3MP::PlayerId>(7), TES3MP::MagicUseSourceKind::Spell, 22,
            TES3MP::MagicUseTargetKind::Player, 8, TES3MP::DirectMagicEffectKind::FireDamage, 4.f,
            value<TES3MP::ServerTick>(5), value<TES3MP::ServerTick>(15) } };
        auto created = TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(5), value<TES3MP::CanonicalRevision>(6),
            value<TES3MP::PlayerId>(7), value<TES3MP::CombatRevision>(8), 75.f, 100.f, 90.f, 120.f, 40.f, 60.f, false,
            actors, selfSkills, players, activeEffects);
        const auto snapshot = std::get<TES3MP::LatestWinsCombatSnapshot>(created);
        const auto decodedSnapshot
            = TES3MP::decodeLatestWinsCombatSnapshot(TES3MP::encodeLatestWinsCombatSnapshot(snapshot));
        const std::array events{ TES3MP::MeleeCombatEvent{ value<TES3MP::PlayerId>(7), value<TES3MP::ActorId>(2),
            value<TES3MP::CombatRevision>(8), value<TES3MP::CombatRevision>(3), 10.f, TES3MP::MeleeDamageStat::Health,
            true, false, false } };
        const std::array actorEvents{ TES3MP::ActorMeleeCombatEvent{ value<TES3MP::ActorId>(2),
            value<TES3MP::PlayerId>(7), value<TES3MP::CombatRevision>(4), value<TES3MP::CombatRevision>(9), 4.f,
            TES3MP::MeleeDamageStat::Health, true, false, false } };
        const std::array magicEvents{ TES3MP::MagicUseCombatEvent{ value<TES3MP::PlayerId>(7),
            TES3MP::MagicUseSourceKind::Spell, 22, TES3MP::MagicUseTargetKind::Player, 8,
            value<TES3MP::CombatRevision>(9), value<TES3MP::CombatRevision>(5), true, 0.f, 5.f, -10.f, -7.f, -3.f, -2.f,
            false } };
        const std::array magicEffectEvents{ TES3MP::MagicEffectCombatEvent{
            value<TES3MP::ActiveMagicEffectId>(3), TES3MP::MagicEffectCombatEventKind::Updated,
            TES3MP::MagicEffectCombatEndReason::None, TES3MP::MagicUseTargetKind::Player, 8,
            TES3MP::DirectMagicEffectKind::FireDamage, 4.f, -0.064f, value<TES3MP::ServerTick>(5),
            value<TES3MP::ServerTick>(15), value<TES3MP::CombatRevision>(5) } };
        const std::array playerEvents{ TES3MP::PlayerMeleeCombatEvent{ value<TES3MP::PlayerId>(7),
            value<TES3MP::PlayerId>(8), value<TES3MP::CombatRevision>(9), value<TES3MP::CombatRevision>(5), 6.f,
            TES3MP::MeleeDamageStat::Fatigue, true, false, false } };
        const std::array selfHitPlayerEvents{ TES3MP::PlayerMeleeCombatEvent{ value<TES3MP::PlayerId>(7),
            value<TES3MP::PlayerId>(7), value<TES3MP::CombatRevision>(9), value<TES3MP::CombatRevision>(5), 6.f,
            TES3MP::MeleeDamageStat::Health, true, false, false } };
        auto batch = std::get<TES3MP::ReliableCombatEventBatch>(
            TES3MP::ReliableCombatEventBatch::create(value<TES3MP::SessionId>(1), TES3MP::SessionGeneration::initial(),
                value<TES3MP::ServerTick>(5), value<TES3MP::CanonicalRevision>(6), events, actorEvents, magicEvents,
                magicEffectEvents, {}, playerEvents));
        const auto decodedBatch = TES3MP::decodeReliableCombatEventBatch(TES3MP::encodeReliableCombatEventBatch(batch));
        const auto invalidSelfPvp = TES3MP::ReliableCombatEventBatch::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(5), value<TES3MP::CanonicalRevision>(6),
            {}, {}, {}, {}, {}, selfHitPlayerEvents);
        return std::get<TES3MP::LatestWinsCombatSnapshot>(decodedSnapshot) == snapshot
            && std::get<TES3MP::ReliableCombatEventBatch>(decodedBatch) == batch
            && std::holds_alternative<TES3MP::CombatReplicationDecodeError>(invalidSelfPvp);
    }

    bool semantic_validation_rejects_nonfinite_and_unsorted()
    {
        const auto selfSkills = skills();
        auto invalidSkills = selfSkills;
        invalidSkills[0].progress = 1.f;
        const std::array unsorted{ TES3MP::ActorCombatSnapshot{ value<TES3MP::ActorId>(2),
                                       TES3MP::CombatRevision::initial(), 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, false },
            TES3MP::ActorCombatSnapshot{
                value<TES3MP::ActorId>(1), TES3MP::CombatRevision::initial(), 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, false } };
        const auto invalid = TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), TES3MP::ServerTick::initial(), TES3MP::CanonicalRevision::initial(),
            value<TES3MP::PlayerId>(1), TES3MP::CombatRevision::initial(), 1.f, 1.f,
            std::numeric_limits<float>::quiet_NaN(), 1.f, 1.f, 1.f, false, {}, selfSkills);
        const auto order = TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), TES3MP::ServerTick::initial(), TES3MP::CanonicalRevision::initial(),
            value<TES3MP::PlayerId>(1), TES3MP::CombatRevision::initial(), 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, false,
            unsorted, selfSkills);
        const auto magicka = TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), TES3MP::ServerTick::initial(), TES3MP::CanonicalRevision::initial(),
            value<TES3MP::PlayerId>(1), TES3MP::CombatRevision::initial(), 1.f, 1.f, 1.f, 1.f, 2e6f, 1.f, false, {},
            selfSkills);
        const std::array fortifiedActors{ TES3MP::ActorCombatSnapshot{
            value<TES3MP::ActorId>(1), TES3MP::CombatRevision::initial(), 120.f, 100.f, 120.f, 100.f, 150.f, 100.f, false } };
        const std::array fortifiedPlayers{ TES3MP::PlayerCombatSnapshot{
            value<TES3MP::PlayerId>(2), TES3MP::CombatRevision::initial(), 120.f, 100.f, 120.f, 100.f, 150.f, 100.f, false } };
        const auto fortified = TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), TES3MP::ServerTick::initial(), TES3MP::CanonicalRevision::initial(),
            value<TES3MP::PlayerId>(1), TES3MP::CombatRevision::initial(), 120.f, 100.f, 120.f, 100.f, 150.f, 100.f, false,
            fortifiedActors, selfSkills, fortifiedPlayers);
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(fortified))
            return false;
        const auto decodedFortified = TES3MP::decodeLatestWinsCombatSnapshot(
            TES3MP::encodeLatestWinsCombatSnapshot(std::get<TES3MP::LatestWinsCombatSnapshot>(fortified)));
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decodedFortified)
            || std::get<TES3MP::LatestWinsCombatSnapshot>(decodedFortified)
                != std::get<TES3MP::LatestWinsCombatSnapshot>(fortified))
            return false;
        std::vector<TES3MP::ActorCombatSnapshot> crowdedActors;
        std::vector<TES3MP::PlayerCombatSnapshot> crowdedPlayers;
        std::vector<TES3MP::PlayerSwingSnapshot> crowdedSwings;
        std::vector<TES3MP::ActorPresentationSnapshot> crowdedPresentation;
        crowdedActors.reserve(TES3MP::MaximumCombatSnapshotActors);
        crowdedPlayers.reserve(16);
        crowdedSwings.reserve(17);
        crowdedPresentation.reserve(TES3MP::MaximumCombatSnapshotActors + 17);
        crowdedSwings.push_back({ value<TES3MP::PlayerId>(1) });
        crowdedPresentation.push_back({ .id = 1, .life = 1, .kind = 1 });
        for (std::size_t i = 0; i < 16; ++i)
        {
            const auto peerId = value<TES3MP::PlayerId>(i + 2);
            crowdedPlayers.push_back({ peerId, TES3MP::CombatRevision::initial(), 50.f, 50.f, 50.f, 50.f, 50.f, 50.f, false });
            crowdedSwings.push_back({ peerId });
            crowdedPresentation.push_back({ .id = peerId.value(), .life = 1, .kind = 1 });
        }
        for (std::size_t i = 0; i < TES3MP::MaximumCombatSnapshotActors; ++i)
        {
            const auto actorId = value<TES3MP::ActorId>(i + 1);
            crowdedActors.push_back({ actorId, TES3MP::CombatRevision::initial(), 50.f, 50.f, 50.f, 50.f, 50.f, 50.f, false });
            crowdedPresentation.push_back({ .id = actorId.value(), .life = 1, .kind = 2 });
        }
        const auto crowded = TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), TES3MP::ServerTick::initial(), TES3MP::CanonicalRevision::initial(),
            value<TES3MP::PlayerId>(1), TES3MP::CombatRevision::initial(), 50.f, 50.f, 50.f, 50.f, 50.f, 50.f, false,
            crowdedActors, selfSkills, crowdedPlayers, {}, crowdedSwings, {}, crowdedPresentation);
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(crowded))
            return false;
        const auto decodedCrowded = TES3MP::decodeLatestWinsCombatSnapshot(
            TES3MP::encodeLatestWinsCombatSnapshot(std::get<TES3MP::LatestWinsCombatSnapshot>(crowded)));
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decodedCrowded)
            || std::get<TES3MP::LatestWinsCombatSnapshot>(decodedCrowded).presentation().size()
                != TES3MP::MaximumCombatSnapshotActors + 17)
            return false;
        const auto progression = TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), TES3MP::ServerTick::initial(), TES3MP::CanonicalRevision::initial(),
            value<TES3MP::PlayerId>(1), TES3MP::CombatRevision::initial(), 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, false, {},
            invalidSkills);
        const std::array invalidLifecycle{ TES3MP::MagicEffectCombatEvent{
            value<TES3MP::ActiveMagicEffectId>(3), TES3MP::MagicEffectCombatEventKind::Ended,
            TES3MP::MagicEffectCombatEndReason::None, TES3MP::MagicUseTargetKind::Player, 2,
            TES3MP::DirectMagicEffectKind::DamageHealth, 1.f, 0.f, value<TES3MP::ServerTick>(1),
            value<TES3MP::ServerTick>(2), TES3MP::CombatRevision::initial() } };
        const auto lifecycle = TES3MP::ReliableCombatEventBatch::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), TES3MP::ServerTick::initial(),
            TES3MP::CanonicalRevision::initial(), {}, {}, {}, invalidLifecycle);
        return std::holds_alternative<TES3MP::CombatReplicationDecodeError>(invalid)
            && std::holds_alternative<TES3MP::CombatReplicationDecodeError>(order)
            && std::holds_alternative<TES3MP::CombatReplicationDecodeError>(magicka)
            && std::holds_alternative<TES3MP::CombatReplicationDecodeError>(progression)
            && std::get<TES3MP::CombatReplicationDecodeError>(lifecycle).code
                == TES3MP::CombatReplicationDecodeErrorCode::InvalidMagicEffect;
    }

    bool actor_casts_reject_malformed_wire_identity()
    {
        namespace Wire = TES3MP::Protocol::Schema::CombatEvent;
        const auto decode = [](uint64_t caster, uint64_t life, uint8_t kind) {
            flatbuffers::FlatBufferBuilder builder;
            const auto header = Wire::CreateCombatEventHeader(builder, 1, 1, 1, 1);
            const std::vector<Wire::MagicUseCombatEvent> events{
                {caster, life, 42, 7, 1, 1, 0, 0, -5, -2, 0, 0,
                    Wire::MagicUseSourceKind::Spell, Wire::MagicUseTargetKind::Player, true, false, kind}};
            const auto root = Wire::CreateReliableCombatEventBatch(builder, header, 0, 0, builder.CreateVectorOfStructs(events));
            Wire::FinishSizePrefixedReliableCombatEventBatchBuffer(builder, root);
            return TES3MP::decodeReliableCombatEventBatch({reinterpret_cast<const std::byte*>(builder.GetBufferPointer()), builder.GetSize()});
        };
        for (const auto& [id, life, kind] : std::array<std::tuple<uint64_t, uint64_t, uint8_t>, 6>{
                {{0, 1, 2}, {7, 0, 2}, {7, 1, 0}, {7, 1, 3}, {7, 1, 255}, {7, uint64_t(UINT32_MAX) + 1, 1}}})
            if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(decode(id, life, kind))) return false;
        const auto actor = decode(7, 3, 2);
        const auto player = decode(7, 2, 1);
        if (!std::holds_alternative<TES3MP::ReliableCombatEventBatch>(actor)
            || !std::holds_alternative<TES3MP::ReliableCombatEventBatch>(player)) return false;
        const auto& a = std::get<TES3MP::ReliableCombatEventBatch>(actor);
        const auto& b = std::get<TES3MP::ReliableCombatEventBatch>(player);
        if (!a.magicEvents()[0].actorCaster() || a.magicEvents()[0].casterLife != 3
            || b.magicEvents()[0].actorCaster() || b.magicEvents()[0].casterLife != 2
            || a.magicEvents()[0].caster == b.magicEvents()[0].caster) return false;
        const std::array mixed{a.magicEvents()[0], b.magicEvents()[0]};
        auto batch = std::get<TES3MP::ReliableCombatEventBatch>(TES3MP::ReliableCombatEventBatch::create(
            value<TES3MP::SessionId>(1), TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(1),
            value<TES3MP::CanonicalRevision>(1), {}, {}, mixed));
        auto bytes = TES3MP::encodeReliableCombatEventBatch(batch);
        if (std::get<TES3MP::ReliableCombatEventBatch>(TES3MP::decodeReliableCombatEventBatch(bytes)) != batch) return false;
        // Reject the prior struct layout at the identifier, before interpreting its fields.
        bytes[11] = std::byte('E');
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(TES3MP::decodeReliableCombatEventBatch(bytes))) return false;
        auto invalid = mixed;
        invalid[0].casterLife = 0;
        return std::holds_alternative<TES3MP::CombatReplicationDecodeError>(TES3MP::ReliableCombatEventBatch::create(
            value<TES3MP::SessionId>(1), TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(1),
            value<TES3MP::CanonicalRevision>(1), {}, {}, invalid));
    }

    bool cast_stages_round_trip_and_reject_invalid_timing()
    {
        std::array actors{TES3MP::ActorCombatSnapshot{value<TES3MP::ActorId>(2),
            value<TES3MP::CombatRevision>(40), 100, 100, 100, 100, 50, 50, false, 8, 3, 2, 9, 20, 30}};
        const auto create = [&] { return TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(40), value<TES3MP::CanonicalRevision>(40),
            value<TES3MP::PlayerId>(1), value<TES3MP::CombatRevision>(40), 100, 100, 100, 100, 50, 50, false, actors, skills()); };
        for (std::uint8_t phase = 1; phase <= 5; ++phase)
        {
            actors[0].castPhase = phase;
            actors[0].castElapsed = phase <= 2 ? 0 : phase == 3 ? 9 : 20;
            const auto value = create();
            if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(value)) return false;
            const auto& snapshot = std::get<TES3MP::LatestWinsCombatSnapshot>(value);
            auto bytes = TES3MP::encodeLatestWinsCombatSnapshot(snapshot);
            const auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(bytes);
            if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
                || std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) != snapshot) return false;
            bytes[11] = std::byte('S');
            if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(TES3MP::decodeLatestWinsCombatSnapshot(bytes))) return false;
        }
        actors[0].castElapsed = 30;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        actors[0].castElapsed = 20; actors[0].castRange = 3;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        actors[0].castRange = 2; actors[0].castId = 0;
        return std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create());
    }

    bool swing_states_round_trip_and_reject_invalid_values()
    {
        std::vector players{TES3MP::PlayerCombatSnapshot{value<TES3MP::PlayerId>(2),
            TES3MP::CombatRevision::initial(), 100, 100}};
        std::vector<TES3MP::PlayerSwingSnapshot> swings{
            {value<TES3MP::PlayerId>(1), 17, 51, 3, 1, 1, 0, .3f, .2f, "weapononehand"},
            {value<TES3MP::PlayerId>(2), 18, 0, 3, 2, 2, 0, .8f, .5f, "handtohand"}};
        const auto create = [&] { return TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(40), value<TES3MP::CanonicalRevision>(40),
            value<TES3MP::PlayerId>(1), value<TES3MP::CombatRevision>(40), 100, 100, 100, 100, 50, 50, false,
            {}, skills(), players, {}, swings); };
        const auto rejected = [&] { return std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create()); };
        for (unsigned phase = 1; phase <= 4; ++phase)
            for (unsigned interruption = 0; interruption <= 4; ++interruption)
            {
                swings[0].phase = static_cast<std::uint8_t>(phase);
                swings[0].interruption = static_cast<std::uint8_t>(interruption);
                swings[0].completion = phase == 4 ? 1.f : .25f;
                const auto made = create();
                if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(made)) return false;
                const auto& snapshot = std::get<TES3MP::LatestWinsCombatSnapshot>(made);
                auto bytes = TES3MP::encodeLatestWinsCombatSnapshot(snapshot);
                const auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(bytes);
                if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
                    || std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) != snapshot) return false;
                bytes[11] = std::byte('3');
                if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(
                        TES3MP::decodeLatestWinsCombatSnapshot(bytes))) return false;
            }
        const auto good = swings;
        swings[0].strength = std::numeric_limits<float>::quiet_NaN();
        if (!rejected()) return false;
        swings = good; swings[0].completion = 1.1f;
        if (!rejected()) return false;
        swings = good; swings[0].phase = 5;
        if (!rejected()) return false;
        swings = good; swings[0].interruption = 5;
        if (!rejected()) return false;
        swings = good; swings[0].direction = 3;
        if (!rejected()) return false;
        swings = good; swings[0].group.assign(65, 'a');
        if (!rejected()) return false;
        swings = good; swings[0].group = "weapon: hit";
        if (!rejected()) return false;
        swings = good; swings[0].command = 0;
        if (!rejected()) return false;
        swings = good; swings[0].targetLife = 0;
        if (!rejected()) return false;
        swings = good; swings[1].playerId = value<TES3MP::PlayerId>(3);
        if (!rejected()) return false;
        swings = good; swings[1].playerId = swings[0].playerId;
        if (!rejected()) return false;
        swings = good; swings.resize(TES3MP::MaximumCombatSnapshotPlayers + 2, good[0]);
        if (!rejected()) return false;
        swings = {{value<TES3MP::PlayerId>(1)}};
        if (!rejected()) return false; // A supported domain must include every visible participant.
        players.clear();
        if (rejected()) return false;
        for (unsigned i = 2; i <= TES3MP::MaximumCombatSnapshotPlayers + 1; ++i)
        {
            players.push_back({value<TES3MP::PlayerId>(i), TES3MP::CombatRevision::initial(), 100, 100});
            swings.push_back({value<TES3MP::PlayerId>(i)});
        }
        const auto made = create();
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(made)) return false;
        const auto& snapshot = std::get<TES3MP::LatestWinsCombatSnapshot>(made);
        const auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(TES3MP::encodeLatestWinsCombatSnapshot(snapshot));
        return std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
            && std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) == snapshot;
    }

    bool knockout_states_round_trip_and_reject_invalid_values()
    {
        TES3MP::KnockoutSnapshot pose{2, 17};
        bool dead = false;
        auto create = [&] {
            const std::array actors{TES3MP::ActorCombatSnapshot{value<TES3MP::ActorId>(1),
                TES3MP::CombatRevision::initial(), 100, 100, 10, 100, -50, 40, dead, 0, 0, 0, 0, 0, 0, pose}};
            const std::array players{TES3MP::PlayerCombatSnapshot{value<TES3MP::PlayerId>(2),
                TES3MP::CombatRevision::initial(), 100, 100, 10, 100, -50, 40, dead, pose}};
            return TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
                TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(40), value<TES3MP::CanonicalRevision>(40),
                value<TES3MP::PlayerId>(1), value<TES3MP::CombatRevision>(40), 100, 100, 10, 100, -50, 40, dead,
                actors, [] { auto values = skills(); values[0].value = 115.f; return values; }(), players, {}, {}, pose);
        };
        for (bool paralyzed : {false, true})
        for (auto state : {0, 1, 2, 3})
            for (auto frame : {0, 17, 1799})
            {
                pose = {static_cast<std::uint8_t>(state), static_cast<std::uint16_t>(state >= 2 ? frame : 0), paralyzed};
                auto made = create();
                if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(made)) return false;
                const auto& snapshot = std::get<TES3MP::LatestWinsCombatSnapshot>(made);
                auto wire = TES3MP::encodeLatestWinsCombatSnapshot(snapshot);
                auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(wire);
                if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
                    || std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) != snapshot) return false;
                wire[11] = std::byte('5'); // The previous struct layout must not decode.
                if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(
                        TES3MP::decodeLatestWinsCombatSnapshot(wire))) return false;
            }
        for (auto invalid : {TES3MP::KnockoutSnapshot{4, 0}, TES3MP::KnockoutSnapshot{1, 1},
                TES3MP::KnockoutSnapshot{0, 1}, TES3MP::KnockoutSnapshot{2, 1800}})
        {
            pose = invalid;
            if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        }
        dead = true; pose = {2, 0};
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        pose = {1, 0, true};
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        pose = {1, 0};
        return std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(create());
    }

    bool player_cast_timeline_rejects_invalid_values()
    {
        TES3MP::ActorPresentationSnapshot p;
        p.id = 1; p.kind = 1; p.cast = 9; p.castPhase = 3; p.castRange = 2;
        p.castElapsed = 3; p.castRelease = 10; p.castStop = 20;
        p.visibility = {1.f, 25.f, 40.f, 60.f, 80.f, 100.f, 120.f, 35.f};
        p.movement = {1.f, 15.f, 1.f, 20.f, 25.f, 30.f, 35.f, 40.f};
        p.movementOwned = true;
        p.visualEffects = {0, 7, 142};
        const auto create = [&] { return TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(40), value<TES3MP::CanonicalRevision>(40),
            value<TES3MP::PlayerId>(1), value<TES3MP::CombatRevision>(40), 100, 100, 100, 100, 100, 100, false,
            {}, skills(), {}, {}, {}, {}, std::span(&p, 1)); };
        const auto valid = p;
        for (unsigned field = 0; field < 9; ++field)
        {
            p = valid;
            switch (field)
            {
                case 0: p.cast = 0; break;
                case 1: p.castPhase = 6; break;
                case 2: p.castRange = 3; break;
                case 3: p.castElapsed = 10; break;
                case 4: p.castRelease = 0; break;
                case 5: p.castStop = 1801; break;
                case 6: p.dead = true; break;
                case 7: p.castPhase = 1; break;
                case 8: p.castPhase = 4; break;
            }
            if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        }
        p = valid;
        p.visibility[7] = std::numeric_limits<float>::quiet_NaN();
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.movement[7] = std::numeric_limits<float>::infinity();
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.movementOwned = false;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.visualEffects = {7, 7};
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.visualEffects = {143};
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.drawState = 3;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.cast = 0; p.castPhase = 0; p.castRange = 0; p.castElapsed = 0; p.castRelease = 0; p.castStop = 0;
        p.dead = true; p.drawState = 1;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.chargeState = 6; p.chargeCompletion = 0.5f;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.chargeState = 0; p.chargeCompletion = 0.5f;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.chargeState = 1; p.chargeCompletion = std::numeric_limits<float>::quiet_NaN();
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.action = 5; p.group = "weapononehand"; p.phase = 2; p.chargeState = 1; p.chargeCompletion = 0.4f;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        p.cast = 0; p.castPhase = 0; p.castRange = 0; p.castElapsed = 0; p.castRelease = 0; p.castStop = 0;
        p.dead = true; p.chargeState = 1; p.chargeCompletion = 0.3f;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        p = valid;
        for (uint8_t drawState = 0; drawState <= 2; ++drawState)
        {
            p.drawState = drawState;
            p.werewolf = (drawState == 1);
            auto made = create();
            if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(made)) return false;
            const auto& snapshot = std::get<TES3MP::LatestWinsCombatSnapshot>(made);
            const auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(TES3MP::encodeLatestWinsCombatSnapshot(snapshot));
            if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
                || std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) != snapshot) return false;
        }
        p = valid;
        p.cast = 0; p.castPhase = 0; p.castRange = 0; p.castElapsed = 0; p.castRelease = 0; p.castStop = 0;
        for (uint8_t cs = 1; cs <= 5; ++cs)
        {
            p.drawState = 1;
            p.group = cs == 5 ? "pickprobe" : "weapononehand";
            p.chargeState = cs;
            p.chargeCompletion = 0.65f;
            auto made = create();
            if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(made)) return false;
            const auto& snapshot = std::get<TES3MP::LatestWinsCombatSnapshot>(made);
            const auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(TES3MP::encodeLatestWinsCombatSnapshot(snapshot));
            if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
                || std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) != snapshot) return false;
        }
        p = valid;
        for (uint8_t phase = 1; phase <= 5; ++phase)
        {
            p.castPhase = phase; p.castElapsed = phase <= 2 ? 0 : phase == 3 ? 3 : 12;
            auto made = create();
            if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(made)) return false;
            const auto& snapshot = std::get<TES3MP::LatestWinsCombatSnapshot>(made);
            auto wire = TES3MP::encodeLatestWinsCombatSnapshot(snapshot);
            const auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(wire);
            if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
                || std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) != snapshot) return false;
            wire[11] = std::byte('7');
            if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(TES3MP::decodeLatestWinsCombatSnapshot(wire))) return false;
        }
        return true;
    }

    bool object_reach_round_trip_and_bounds()
    {
        TES3MP::ActorPresentationSnapshot pose;
        pose.id = 1; pose.kind = 1; pose.telekinesis = 20;
        const auto create = [&] { return TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(40), value<TES3MP::CanonicalRevision>(40),
            value<TES3MP::PlayerId>(1), value<TES3MP::CombatRevision>(40), 100, 100, 100, 100, 100, 100, false,
            {}, skills(), {}, {}, {}, {}, std::span(&pose, 1)); };
        const auto made = create();
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(made)) return false;
        const auto& snapshot = std::get<TES3MP::LatestWinsCombatSnapshot>(made);
        const auto wire = TES3MP::encodeLatestWinsCombatSnapshot(snapshot);
        const auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(wire);
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
            || std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) != snapshot) return false;
        for (const float magnitude : {-1.f, 512001.f, std::numeric_limits<float>::infinity(),
                std::numeric_limits<float>::quiet_NaN()})
        {
            pose.telekinesis = magnitude;
            if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create())) return false;
        }
        return true;
    }

    bool physical_projectiles_round_trip_and_reject_invalid_values()
    {
        std::vector<TES3MP::PhysicalProjectileSnapshot> flights{
            {1, 0, 1, 1, 9, 32, "iron arrow", {10, 20, 110}, {0, 300, -10}},
            {2, 1, 7, 3, 12, 35, "steel bolt", {14, 25, 90}, {0, 0, 0}}};
        const auto create = [&] { return TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(40), value<TES3MP::CanonicalRevision>(40),
            value<TES3MP::PlayerId>(1), value<TES3MP::CombatRevision>(40), 100, 100, 100, 100, 100, 100, false,
            {}, skills(), {}, {}, {}, {}, {}, flights); };
        const auto good = flights;
        auto made = create();
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(made)) return false;
        const auto& original = std::get<TES3MP::LatestWinsCombatSnapshot>(made);
        const auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(TES3MP::encodeLatestWinsCombatSnapshot(original));
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
            || std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) != original) return false;
        const auto rejected = [&] { return std::holds_alternative<TES3MP::CombatReplicationDecodeError>(create()); };
        flights = good; flights[1] = flights[0];
        if (!rejected()) return false;
        flights = good; flights[0].position[0] = std::numeric_limits<float>::quiet_NaN();
        if (!rejected()) return false;
        flights = good; flights[0].velocity[2] = 50001.f;
        if (!rejected()) return false;
        flights = good; flights[0].terminal = 3;
        if (!rejected()) return false;
        flights = good; flights[0].releaseTick = 41;
        if (!rejected()) return false;
        flights = good; flights[0].record.clear();
        if (!rejected()) return false;
        flights = good; flights.resize(TES3MP::MaximumReplicatedPhysicalProjectiles + 1, good.back());
        return rejected();
    }

    bool magic_visuals_round_trip_and_reject_invalid_values()
    {
        std::vector<TES3MP::MagicProjectileSnapshot> flights{
            {1, 0, 1, 1, 91, "fireball", {10, 20, 110}, {0, 300, 0}},
            {2, 1, 7, 3, 92, "ench_fire", {14, 25, 90}, {0, 200, 0}}};
        const auto make = [&] { return TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(40), value<TES3MP::CanonicalRevision>(40),
            value<TES3MP::PlayerId>(1), value<TES3MP::CombatRevision>(40), 100, 100, 100, 100, 100, 100, false,
            {}, skills(), {}, {}, {}, {}, {}, {}, flights); };
        const auto good = flights;
        const auto made = make();
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(made)) return false;
        const auto& original = std::get<TES3MP::LatestWinsCombatSnapshot>(made);
        const auto decoded = TES3MP::decodeLatestWinsCombatSnapshot(TES3MP::encodeLatestWinsCombatSnapshot(original));
        if (!std::holds_alternative<TES3MP::LatestWinsCombatSnapshot>(decoded)
            || std::get<TES3MP::LatestWinsCombatSnapshot>(decoded) != original) return false;
        const auto rejected = [&] { return std::holds_alternative<TES3MP::CombatReplicationDecodeError>(make()); };
        flights = good; flights[1] = flights[0]; if (!rejected()) return false;
        flights = good; flights[0].position[0] = std::numeric_limits<float>::quiet_NaN(); if (!rejected()) return false;
        flights = good; flights[0].sourceKind = 2; if (!rejected()) return false;
        flights = good; flights[0].record.clear(); if (!rejected()) return false;
        flights = good; flights.resize(TES3MP::MaximumReplicatedMagicProjectiles + 1, good.back());
        if (!rejected()) return false;

        std::vector<TES3MP::MagicImpactCue> cues{
            {1, 0, 1, 1, 91, "fireball", {10, 200, 80}}};
        const auto event = [&] { return TES3MP::ReliableCombatEventBatch::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(40),
            value<TES3MP::CanonicalRevision>(40), {}, {}, {}, {}, cues); };
        const auto built = event();
        if (!std::holds_alternative<TES3MP::ReliableCombatEventBatch>(built)) return false;
        const auto& batch = std::get<TES3MP::ReliableCombatEventBatch>(built);
        const auto unpacked = TES3MP::decodeReliableCombatEventBatch(TES3MP::encodeReliableCombatEventBatch(batch));
        if (!std::holds_alternative<TES3MP::ReliableCombatEventBatch>(unpacked)
            || std::get<TES3MP::ReliableCombatEventBatch>(unpacked) != batch) return false;
        cues[0].range = 3;
        if (!std::holds_alternative<TES3MP::ReliableCombatEventBatch>(event())) return false;
        cues[0].range = 4;
        if (!std::holds_alternative<TES3MP::CombatReplicationDecodeError>(event())) return false;
        cues[0].range = 1;
        cues[0].position[1] = std::numeric_limits<float>::infinity();
        return std::holds_alternative<TES3MP::CombatReplicationDecodeError>(event());
    }

    bool spell_applications_round_trip_and_reject_invalid_results()
    {
        TES3MP::MagicImpactCue cue{1, 0, 1, 4, 91, "mixed_spell", {}, 1};
        cue.presentation = 1; cue.targetKind = 2; cue.target = 81; cue.targetLife = 3; cue.ordinal = 7;
        const auto build = [&] { return TES3MP::ReliableCombatEventBatch::create(value<TES3MP::SessionId>(1),
            TES3MP::SessionGeneration::initial(), value<TES3MP::ServerTick>(40),
            value<TES3MP::CanonicalRevision>(40), {}, {}, {}, {}, {&cue, 1}); };
        const auto roundTrip = [&] {
            const auto created = build();
            const auto* batch = std::get_if<TES3MP::ReliableCombatEventBatch>(&created);
            if (!batch) return false;
            const auto decoded = TES3MP::decodeReliableCombatEventBatch(TES3MP::encodeReliableCombatEventBatch(*batch));
            const auto* result = std::get_if<TES3MP::ReliableCombatEventBatch>(&decoded);
            return result && *result == *batch;
        };
        const auto rejects = [&] { return std::holds_alternative<TES3MP::CombatReplicationDecodeError>(build()); };
        for (uint8_t outcome = 0; outcome <= 5; ++outcome)
        { cue.outcome = outcome; if (!roundTrip()) return false; }
        cue.ordinal = TES3MP::MaximumMagicSourceEffects - 1; if (!roundTrip()) return false;
        const auto valid = cue;
        cue.outcome = 6; if (!rejects()) return false;
        cue = valid; cue.targetLife = 0; if (!rejects()) return false;
        cue = valid; cue.target = 0; if (!rejects()) return false;
        cue = valid; cue.targetKind = 5; if (!rejects()) return false;
        cue = valid; cue.ordinal = TES3MP::MaximumMagicSourceEffects; if (!rejects()) return false;
        cue = valid; cue.objectSound = 1; if (!rejects()) return false;
        cue = valid; cue.presentation = 2; if (!rejects()) return false;
        cue = {1, 0, 1, 4, 91, "mixed_spell", {}, 3}; cue.presentation = 2;
        for (uint8_t school = 0; school < 6; ++school)
        { cue.school = school; if (!roundTrip()) return false; }
        cue.school = 6; if (!rejects()) return false;
        cue.school = 0; cue.presentation = 3;
        return roundTrip();
    }

    bool frame_classes_are_pinned()
    {
        const auto command = TES3MP::messageDescriptor(TES3MP::MessageKind::ClientMeleeAttackCommand);
        const auto magic = TES3MP::messageDescriptor(TES3MP::MessageKind::ClientMagicUseCommand);
        const auto event = TES3MP::messageDescriptor(TES3MP::MessageKind::ReliableCombatEventBatch);
        const auto snapshot = TES3MP::messageDescriptor(TES3MP::MessageKind::LatestWinsCombatSnapshot);
        return command && magic && event && snapshot && command->messageClass == TES3MP::MessageClass::ReliableOperation
            && magic->messageClass == TES3MP::MessageClass::ReliableOperation
            && event->messageClass == TES3MP::MessageClass::ReliableOperation
            && snapshot->messageClass == TES3MP::MessageClass::LatestWinsSnapshot;
    }
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "spell-applications")
        return spell_applications_round_trip_and_reject_invalid_results() ? 0 : 1;
    if (argc == 2 && std::string_view(argv[1]) == "actor-casts")
        return actor_casts_reject_malformed_wire_identity() ? 0 : 1;
    if (argc == 2 && std::string_view(argv[1]) == "object-reach")
        return object_reach_round_trip_and_bounds() ? 0 : 1;
    if (argc == 2 && std::string_view(argv[1]) == "player-casts")
        return player_cast_timeline_rejects_invalid_values() ? 0 : 1;
    if (argc == 2 && std::string_view(argv[1]) == "projectiles")
        return physical_projectiles_round_trip_and_reject_invalid_values()
            && magic_visuals_round_trip_and_reject_invalid_values() ? 0 : 1;
    return command_round_trips_and_is_bounded() && magic_command_round_trips_and_is_bounded()
            && object_reach_round_trip_and_bounds() && snapshots_and_events_round_trip() && semantic_validation_rejects_nonfinite_and_unsorted()
            && actor_casts_reject_malformed_wire_identity() && cast_stages_round_trip_and_reject_invalid_timing()
            && swing_states_round_trip_and_reject_invalid_values()
            && player_cast_timeline_rejects_invalid_values() && knockout_states_round_trip_and_reject_invalid_values() && frame_classes_are_pinned()
        ? 0
        : 1;
}
