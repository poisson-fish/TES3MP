#include <tes3mp/compact_wire.hpp>
#include <tes3mp/personal_dialogue.hpp>
#include <tes3mp/protocol_frame.hpp>
#include <tes3mp/test_support/test_runner.hpp>

#include <cmath>
#include <iostream>
#include <string_view>
#include <vector>

namespace
{
    bool check(bool cond, std::string_view msg)
    {
        if (!cond)
            std::cerr << "FAILED: " << msg << '\n';
        return cond;
    }

    template <class T>
    T id(std::uint64_t v)
    {
        return *T::fromValue(v);
    }

    bool controlsRoundTripAndBudget()
    {
        TES3MP::CompactPlayerControls input;
        input.observedCanonicalRevision = 420;
        input.expectedAuthorityEpoch = 3;
        TES3MP::CompactControlInput first;
        first.inputSequence = 100;
        first.inputTick = 500;
        first.mode = TES3MP::LocomotionMode::Run;
        first.rootFacing = TES3MP::Turn32::fromValue(0x12345678u);
        first.controls = { 0, 1024, 0, TES3MP::Turn32::fromValue(0x00102030u), true, 1, 2 };
        TES3MP::CompactControlInput second = first;
        second.inputSequence = 101;
        second.inputTick = 501;
        second.controls.jump = false;
        input.samples = { first };

        const auto singleBytes = TES3MP::encodeCompactPlayerControls(input);
        if (!check(!singleBytes.empty() && singleBytes.size() <= 32,
                "single CompactPlayerControls exceeded 32 B budget"))
            return false;
        const auto singleDecoded = TES3MP::decodeCompactPlayerControls(singleBytes);
        if (!check(singleDecoded && *singleDecoded == input, "single CompactPlayerControls round-trip failed"))
            return false;

        input.samples.push_back(second);
        const auto redunBytes = TES3MP::encodeCompactPlayerControls(input);
        if (!check(!redunBytes.empty() && redunBytes.size() <= 50,
                "2-sample CompactPlayerControls exceeded 50 B budget"))
            return false;
        const auto redunDecoded = TES3MP::decodeCompactPlayerControls(redunBytes);
        if (!check(redunDecoded && *redunDecoded == input, "2-sample CompactPlayerControls round-trip failed"))
            return false;

        // Adversarial truncation & trailing byte rejection.
        if (!check(!TES3MP::decodeCompactPlayerControls(std::span(redunBytes).first(redunBytes.size() - 1)),
                "truncated controls accepted"))
            return false;
        auto trailing = redunBytes;
        trailing.push_back(std::byte{ 0 });
        return check(!TES3MP::decodeCompactPlayerControls(trailing), "trailing control byte accepted");
    }

    bool doorUpdateAndGroundPatchRoundTrip()
    {
        TES3MP::ReliableDoorStateUpdate doorUpdate;
        doorUpdate.serverTick = id<TES3MP::ServerTick>(900);
        doorUpdate.canonicalRevision = id<TES3MP::CanonicalRevision>(905);
        doorUpdate.cell = TES3MP::CellId::exterior(id<TES3MP::CellSpaceId>(1), -2, -9);
        doorUpdate.doors.push_back(TES3MP::NativeDoorSnapshot{
            (std::uint64_t{ 1 } << 63u) | 12345u, 7u, 1.25f, 0.05f, 1u, false, 25u, 2u });
        const auto doorBytes = TES3MP::encodeReliableDoorStateUpdate(doorUpdate);
        if (!check(!doorBytes.empty() && doorBytes.size() <= 48, "single door update exceeded 48 B"))
            return false;
        const auto doorDecoded = TES3MP::decodeReliableDoorStateUpdate(doorBytes);
        if (!check(doorDecoded && *doorDecoded == doorUpdate, "door update round-trip failed"))
            return false;

        TES3MP::ReliableGroundCellPatch patch;
        patch.serverTick = id<TES3MP::ServerTick>(901);
        patch.canonicalRevision = id<TES3MP::CanonicalRevision>(906);
        patch.cell = TES3MP::CellId::exterior(id<TES3MP::CellSpaceId>(1), -2, -9);
        patch.nativeWorld = true;
        const auto stackId = id<TES3MP::ItemStackId>((std::uint64_t{ 1 } << 63u) | 555u);
        patch.items.push_back({
            TES3MP::CanonicalItemStack{ stackId, id<TES3MP::ItemPrototypeId>(42), 3, 100, 50,
                id<TES3MP::ActorPrototypeId>(9) },
            TES3MP::Position3(-16384, -73728, 1024),
            id<TES3MP::WorldItemRevision>(12) });
        patch.presentation.push_back({ stackId, { 0.1f, 0.2f, 0.3f }, 1.0f });
        patch.nativePlacements.push_back((std::uint64_t{ 1 } << 63u) | 555u);
        patch.doors = doorUpdate.doors;
        patch.actorSpawns.push_back({ (std::uint64_t{ 1 } << 63u) | 777u, (std::uint64_t{ 2 } << 62u) | 11u });
        patch.removedContainers.push_back(id<TES3MP::ContainerId>((std::uint64_t{ 1 } << 63u) | 900u));
        patch.removedContainers.push_back(id<TES3MP::ContainerId>((std::uint64_t{ 1 } << 63u) | 901u));
        const auto patchBytes = TES3MP::encodeReliableGroundCellPatch(patch);
        const auto patchDecoded = TES3MP::decodeReliableGroundCellPatch(patchBytes);
        if (!check(patchDecoded && *patchDecoded == patch, "ground cell patch round-trip failed"))
            return false;
        // Unsorted/duplicate removedContainers must be rejected by encoder.
        auto badPatch = patch;
        badPatch.removedContainers = { id<TES3MP::ContainerId>(20), id<TES3MP::ContainerId>(10) };
        return check(TES3MP::encodeReliableGroundCellPatch(badPatch).empty(),
            "unsorted removedContainers accepted");
    }

    bool equipmentUpdateSparseRoundTrip()
    {
        TES3MP::ReliableEquipmentUpdate eq;
        eq.serverTick = id<TES3MP::ServerTick>(50);
        eq.canonicalRevision = id<TES3MP::CanonicalRevision>(51);
        eq.completeBaseline = true;
        eq.characterBodies = true;
        eq.physicalScope = 1;
        TES3MP::PublicEquipmentMember m{ id<TES3MP::PlayerId>(1) };
        m.slots[0] = id<TES3MP::ItemPrototypeId>(100);
        m.slots[16] = id<TES3MP::ItemPrototypeId>(200);
        eq.members.push_back(m);
        TES3MP::PublicActorEquipmentMember a{ id<TES3MP::ContainerId>((std::uint64_t{ 1 } << 63u) | 888u) };
        a.slots[8] = id<TES3MP::ItemPrototypeId>(300);
        eq.actors.push_back(a);
        eq.appearances.push_back({ id<TES3MP::PlayerId>(1),
            TES3MP::CharacterAppearance{ id<TES3MP::RaceRecordId>(1), id<TES3MP::HeadRecordId>(2),
                id<TES3MP::HairRecordId>(3), TES3MP::CharacterSex::Male } });
        std::array<TES3MP::CombatSkillSnapshot, TES3MP::ReplicatedCombatSkillCount> skills{};
        for (std::size_t i = 0; i < skills.size(); ++i)
            skills[i] = { static_cast<TES3MP::ReplicatedCombatSkill>(i), 30.f + static_cast<float>(i), 0.25f };
        eq.selfSkills = skills;

        const auto bytes = TES3MP::encodeReliableEquipmentUpdate(eq);
        if (!check(!bytes.empty() && bytes.size() < 260, "sparse equipment update unexpectedly large"))
            return false;
        const auto decoded = TES3MP::decodeReliableEquipmentUpdate(bytes);
        return check(decoded && *decoded == eq, "equipment update round-trip failed");
    }

    bool crowded64PlayerMtuPackingAndBudget()
    {
        // Simulate a crowded town hub: 64 players (30 moving) + 60 NPCs (15 moving)
        // + 10 active combat/presentation deltas, verifying shared once-per-entity
        // encoding, strict <= 1,150 B framed MTU chunks, and exact decode.
        const auto tick = id<TES3MP::ServerTick>(12000);
        const auto rev = id<TES3MP::CanonicalRevision>(12005);

        TES3MP::CompactWorldSelfHeader selfHeader;
        selfHeader.acknowledgedCommandSequence = id<TES3MP::CommandSequence>(400);
        TES3MP::CompactPlayerSpatialDelta selfSpatial;
        selfSpatial.playerId = id<TES3MP::PlayerId>(1);
        selfSpatial.entityId = id<TES3MP::EntityId>(1);
        selfSpatial.appearanceId = id<TES3MP::AppearanceId>(1);
        selfSpatial.entityRevision = id<TES3MP::EntityRevision>(12000);
        selfSpatial.authorityEpoch = id<TES3MP::AuthorityEpoch>(1);
        selfSpatial.cell = TES3MP::CellId::exterior(id<TES3MP::CellSpaceId>(1), -2, -9);
        selfSpatial.position = TES3MP::Position3(-10240000, -70000000, 128000);
        selfSpatial.orientation = TES3MP::Orientation3(
            TES3MP::Turn32::fromValue(0x11223344u), TES3MP::Turn32::fromValue(0), TES3MP::Turn32::fromValue(0x55667788u));
        selfSpatial.linearVelocity = TES3MP::LinearVelocity3(512, -256, 0);
        selfSpatial.locomotionMode = TES3MP::LocomotionMode::Run;
        selfSpatial.exactLocal = true;
        selfHeader.selfSpatial = selfSpatial;
        selfHeader.selfPhysics = TES3MP::PlayerPhysicsBaseline{ { 1.f, 2.f, 0.f }, { 10.f, 20.f, 30.f },
            0.f, 20.f, 0u, true, false, false, 400u, false, false };

        std::vector<TES3MP::PreEncodedSlice> playerOwned;
        std::vector<std::span<const std::byte>> playerSpans;
        for (std::uint64_t p = 2; p <= 31; ++p)
        {
            TES3MP::CompactPlayerSpatialDelta d;
            d.playerId = id<TES3MP::PlayerId>(p);
            d.position = TES3MP::Position3(-10240000 + static_cast<std::int64_t>(p * 500), -70000000, 128000);
            d.orientation = TES3MP::Orientation3(
                TES3MP::Turn32::fromValue(0x01000000u), TES3MP::Turn32::fromValue(0), TES3MP::Turn32::fromValue(0x80000000u));
            d.linearVelocity = TES3MP::LinearVelocity3(160, 0, 0);
            d.locomotionMode = TES3MP::LocomotionMode::Run;
            playerOwned.push_back(TES3MP::encodeCompactPlayerSpatialSlice(d));
            if (!check(playerOwned.back().size() <= 28, "moving peer spatial slice exceeded 28 B"))
                return false;
        }
        for (const auto& s : playerOwned)
            playerSpans.push_back(s);

        std::vector<TES3MP::PreEncodedSlice> npcOwned;
        std::vector<std::span<const std::byte>> npcSpans;
        for (std::uint64_t n = 1; n <= 15; ++n)
        {
            TES3MP::CompactNpcMotionDelta m;
            m.placement = (std::uint64_t{ 1 } << 63u) | (10000u + n);
            m.tick = tick.value();
            m.position = { -10000.f + static_cast<float>(n), -68000.f, 125.f };
            m.velocity = { 120.f, -30.f, 0.f };
            m.yaw = 1.5f;
            npcOwned.push_back(TES3MP::encodeCompactNpcMotionSlice(m, tick));
            if (!check(npcOwned.back().size() <= 26, "moving NPC motion slice exceeded 26 B"))
                return false;
        }
        for (const auto& s : npcOwned)
            npcSpans.push_back(s);

        std::vector<TES3MP::PreEncodedSlice> combatOwned;
        std::vector<std::span<const std::byte>> combatSpans;
        std::vector<TES3MP::PreEncodedSlice> presOwned;
        std::vector<std::span<const std::byte>> presSpans;
        for (std::uint64_t k = 1; k <= 10; ++k)
        {
            TES3MP::CompactCombatVitalsDelta c;
            c.kind = 2;
            c.id = (std::uint64_t{ 1 } << 63u) | (10000u + k);
            c.combatRevision = tick.value();
            c.health = 75.f;
            combatOwned.push_back(TES3MP::encodeCompactCombatVitalsSlice(c, tick));

            TES3MP::CompactPresentationDelta pr;
            pr.snapshot.id = c.id;
            pr.snapshot.kind = 2;
            pr.snapshot.life = 1;
            pr.snapshot.movementOwned = true;
            pr.snapshot.drawState = 1;
            pr.snapshot.action = k;
            pr.snapshot.phase = 2;
            pr.snapshot.direction = 1;
            pr.snapshot.strength = 0.8f;
            pr.snapshot.completion = 0.5f;
            pr.snapshot.rate = 2.0f;
            pr.snapshot.group = "weapononehand";
            presOwned.push_back(TES3MP::encodeCompactPresentationSlice(pr));
            if (!check(presOwned.back().size() <= 42, "active presentation slice exceeded 42 B"))
                return false;
        }
        for (const auto& s : combatOwned) combatSpans.push_back(s);
        for (const auto& s : presOwned) presSpans.push_back(s);

        const auto chunks = TES3MP::packCompactWorldSnapshotChunks(
            tick, rev, selfHeader, playerSpans, npcSpans, combatSpans, presSpans);
        if (!check(!chunks.empty() && chunks.size() <= 3, "unexpected chunk count for 30 peers + 15 NPCs + 10 active combat"))
            return false;

        std::size_t totalFramedBytes = 0;
        std::size_t decodedPlayers = 0, decodedNpcs = 0, decodedCombat = 0, decodedPres = 0;
        bool sawSelf = false;
        for (std::size_t i = 0; i < chunks.size(); ++i)
        {
            const auto framed = TES3MP::encodeProtocolFrame(
                TES3MP::MessageClass::LatestWinsSnapshot, TES3MP::MessageKind::CompactWorldSnapshotChunk, chunks[i]);
            if (!check(std::holds_alternative<std::vector<std::byte>>(framed), "MTU chunk framing failed"))
                return false;
            const auto& frameBytes = std::get<std::vector<std::byte>>(framed);
            if (!check(frameBytes.size() <= 1150, "chunk exceeded single-MTU 1,150 B ceiling"))
                return false;
            totalFramedBytes += frameBytes.size();

            const auto decoded = TES3MP::decodeCompactWorldSnapshotChunk(chunks[i]);
            if (!check(decoded.has_value() && decoded->chunkIndex == i && decoded->chunkCount == chunks.size(),
                    "chunk decode failed"))
                return false;
            if (decoded->selfHeader)
            {
                sawSelf = true;
                if (!check(decoded->selfHeader->selfSpatial == selfSpatial
                        && decoded->selfHeader->selfPhysics == selfHeader.selfPhysics,
                        "lossless self spatial/physics mismatch"))
                    return false;
            }
            decodedPlayers += decoded->players.size();
            decodedNpcs += decoded->npcMotions.size();
            decodedCombat += decoded->combatDeltas.size();
            decodedPres += decoded->presentationDeltas.size();
        }
        std::cout << "PASS compact-wire 64p-hub tick: chunks=" << chunks.size()
                  << " total_framed_bytes=" << totalFramedBytes
                  << " (at 30 Hz = " << (totalFramedBytes * 30 / 1024) << " KB/s)\n";
        return check(sawSelf && decodedPlayers == 30 && decodedNpcs == 15 && decodedCombat == 10 && decodedPres == 10
                && totalFramedBytes <= 2048,
            "64p hub tick decode counts or bandwidth budget failed");
    }

    bool aiCrimeJailAndVoiceWireRoundTrip()
    {
        const auto tick = id<TES3MP::ServerTick>(99);
        const auto rev = id<TES3MP::CanonicalRevision>(123);

        TES3MP::ReliableEquipmentUpdate eq;
        eq.serverTick = tick;
        eq.canonicalRevision = rev;
        std::array<TES3MP::AllSkillSnapshot, TES3MP::ReplicatedAllSkillCount> skills{};
        for (std::size_t i = 0; i < skills.size(); ++i)
            skills[i] = { static_cast<float>(20 + i), 0.25f };
        eq.selfAllSkills = skills;
        eq.selfCrimeState = TES3MP::PlayerCrimeState{ 1400, true, std::uint8_t{ 0 } };
        eq.jailServed = TES3MP::JailServedCue{ 14, { "You served 14 days in prison.", "Your Sneak skill increased to 36." } };
        eq.voiceCues.push_back(TES3MP::ActorVoiceCue{ (std::uint64_t{ 1 } << 63u) | 42u, 2, 5, "vo/i/m/thf_im001.mp3", "Stop, thief!" });
        eq.notifications.push_back("Your crime has been reported.");
        eq.pickpocketSession = TES3MP::PickpocketSessionCue{ (std::uint64_t{ 1 } << 63u) | 77u, 1, true };

        const auto eqBytes = TES3MP::encodeReliableEquipmentUpdate(eq);
        const auto eqDecoded = TES3MP::decodeReliableEquipmentUpdate(eqBytes);
        if (!check(eqDecoded.has_value() && *eqDecoded == eq, "AI/crime/jail/voice equipment update round-trip failed"))
            return false;

        auto badEq = eq;
        badEq.selfCrimeState->bounty = -1;
        if (!check(TES3MP::encodeReliableEquipmentUpdate(badEq).empty(), "negative bounty should fail encode"))
            return false;

        TES3MP::CompactNpcMotionDelta m;
        m.placement = (std::uint64_t{ 1 } << 63u) | 555u;
        m.tick = tick.value();
        m.position = { 10.f, 20.f, 30.f };
        m.velocity = { 180.f, 0.f, 0.f };
        m.yaw = 1.25f;
        m.locomotion = TES3MP::LocomotionMode::Run;
        m.idleAnim = 3;
        m.headTracking = true;
        m.headYaw = 0.5f;
        m.headPitch = 0.1f;
        const auto slice = TES3MP::encodeCompactNpcMotionSlice(m, tick);
        std::array<std::span<const std::byte>, 1> npcSpans{ slice };
        const auto chunks = TES3MP::packCompactWorldSnapshotChunks(tick, rev, std::nullopt, {}, npcSpans, {}, {});
        if (!check(chunks.size() == 1, "npc motion chunk pack failed"))
            return false;
        const auto decodedChunk = TES3MP::decodeCompactWorldSnapshotChunk(chunks[0]);
        if (!check(decodedChunk.has_value() && decodedChunk->npcMotions.size() == 1
                && decodedChunk->npcMotions[0].locomotion == TES3MP::LocomotionMode::Run
                && decodedChunk->npcMotions[0].idleAnim == 3
                && decodedChunk->npcMotions[0].headTracking,
                "npc motion locomotion/idle/headTrack round-trip failed"))
            return false;

        // Wide NPC velocity (> 4096 u/s, e.g., high-speed knockback/fall) must round-trip losslessly,
        // while velocities exceeding the 50,000 u/s ceiling must still be rejected fail-closed.
        auto wideMotion = m;
        wideMotion.velocity = { 12000.f, -5500.f, 0.f };
        const auto wideSlice = TES3MP::encodeCompactNpcMotionSlice(wideMotion, tick);
        std::array<std::span<const std::byte>, 1> wideSpans{ wideSlice };
        const auto wideChunks = TES3MP::packCompactWorldSnapshotChunks(tick, rev, std::nullopt, {}, wideSpans, {}, {});
        const auto decodedWide = wideChunks.size() == 1
            ? TES3MP::decodeCompactWorldSnapshotChunk(wideChunks[0])
            : std::nullopt;
        if (!check(decodedWide.has_value() && decodedWide->npcMotions.size() == 1
                && decodedWide->npcMotions[0].velocity[0] == 12000.f
                && decodedWide->npcMotions[0].velocity[1] == -5500.f,
                "wide NPC velocity compact wire round-trip failed"))
            return false;

        auto absurdMotion = m;
        absurdMotion.velocity = { 60000.f, 0.f, 0.f };
        const auto absurdSlice = TES3MP::encodeCompactNpcMotionSlice(absurdMotion, tick);
        std::array<std::span<const std::byte>, 1> absurdSpans{ absurdSlice };
        const auto absurdChunks = TES3MP::packCompactWorldSnapshotChunks(tick, rev, std::nullopt, {}, absurdSpans, {}, {});
        if (!check(absurdChunks.size() == 1 && !TES3MP::decodeCompactWorldSnapshotChunk(absurdChunks[0]).has_value(),
                "out-of-bounds wide NPC velocity must reject"))
            return false;

        TES3MP::ReliablePersonalDialogue pd{
            id<TES3MP::SessionId>(1), id<TES3MP::SessionGeneration>(1), tick, rev,
            TES3MP::StockDialogueStory, 3, (std::uint64_t{ 1 } << 63u) | 88u, 1, 7,
            "@greeting", "Halt! Pay your fine or serve your sentence.",
            { { "Pay fine", 0 }, { "Go to jail", 1 }, { "Resist arrest", 2 } },
            {}, {}, {}, {}, std::nullopt, false, std::nullopt,
            true, true, 45
        };
        const auto pdBytes = TES3MP::encodeReliablePersonalDialogue(pd);
        const auto pdDecoded = TES3MP::decodeReliablePersonalDialogue(pdBytes);
        if (!check(pdDecoded.has_value() && *pdDecoded == pd, "forced arrest personal dialogue round-trip failed"))
            return false;

        auto badPd = pd;
        badPd.choices.clear();
        if (!check(!TES3MP::validPersonalDialogue(badPd), "lockMovement without pending choices must reject"))
            return false;

        return true;
    }
}

TES3MP_TEST_CASE("protocol.compact_wire")
{
    TES3MP_REQUIRE(controlsRoundTripAndBudget());
    TES3MP_REQUIRE(doorUpdateAndGroundPatchRoundTrip());
    TES3MP_REQUIRE(equipmentUpdateSparseRoundTrip());
    TES3MP_REQUIRE(crowded64PlayerMtuPackingAndBudget());
    TES3MP_REQUIRE(aiCrimeJailAndVoiceWireRoundTrip());
}
