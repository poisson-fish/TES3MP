#include "adapter.hpp"
#include "actor_presentation.hpp"
#include "client_connection.hpp"
#include "movement_mapping.hpp"
#include "player_profile_manager.hpp"
#include "providers.hpp"
#include "remote_motion.hpp"
#include <tes3mp/client_locomotion.hpp>

#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <vector>

namespace
{
    void require(bool value, int line)
    {
        if (!value)
        {
            std::cerr << "adapter_tests failure at line " << line << std::endl;
            std::abort();
        }
    }

    template <class T>
    T value(std::uint64_t raw)
    {
        return T::fromValue(raw).value();
    }

    TES3MP::SpatialEntitySnapshot remoteSample(std::uint64_t tick, std::uint64_t revision, std::int64_t x,
        std::int64_t velocity = 4096, std::uint64_t epoch = 1,
        TES3MP::LocomotionMode mode = TES3MP::LocomotionMode::Walk)
    {
        const auto zero = TES3MP::Turn32::fromValue(0);
        return TES3MP::SpatialEntitySnapshot(value<TES3MP::ServerTick>(tick), value<TES3MP::PlayerId>(1),
            value<TES3MP::EntityId>(2), value<TES3MP::AppearanceId>(1), value<TES3MP::EntityRevision>(revision),
            value<TES3MP::AuthorityEpoch>(epoch),
            TES3MP::Transform(TES3MP::CellId::interior(value<TES3MP::CellSpaceId>(7)), TES3MP::Position3(x, 0, 0),
                TES3MP::Orientation3(zero, zero, zero)),
            TES3MP::LinearVelocity3(velocity, 0, 0), mode);
    }

    TES3MP::ServerHello serverHello(bool pose = false, bool actors = false, bool interactiveObjects = false,
        bool inventory = false, bool combat = false, std::uint16_t minor = 2, bool dialogueChoices = false,
        bool weather = false, bool worldTime = false, bool waitRest = false, bool instantMagic = false,
        bool playerAppearances = false, bool respawn = false, bool ambient = false, bool personal = false)
    {
        auto versions = std::get<TES3MP::ProtocolVersionRange>(TES3MP::ProtocolVersionRange::create(1, minor, minor));
        std::vector<TES3MP::CapabilityId> capabilities;
        if (ambient) capabilities.push_back(TES3MP::ambientPresentationCapability());
        if (personal)
            capabilities.push_back(TES3MP::personalDialogueCapability());
        if (pose)
            capabilities.push_back(TES3MP::vrPoseCapability());
        if (actors)
            capabilities.push_back(TES3MP::actorReplicationCapability());
        if (interactiveObjects)
            capabilities.push_back(TES3MP::interactiveObjectReplicationCapability());
        if (inventory)
            capabilities.push_back(TES3MP::inventoryReplicationCapability());
        if (playerAppearances)
            capabilities.push_back(TES3MP::playerAppearanceCapability());
        if (combat)
            capabilities.push_back(TES3MP::combatReplicationCapability());
        if (respawn)
        {
            capabilities.push_back(TES3MP::playerLifeReplicationCapability());
            capabilities.push_back(TES3MP::playerRespawnCapability());
        }
        if (dialogueChoices)
            capabilities.push_back(TES3MP::dialogueChoiceCapability());
        if (weather)
            capabilities.push_back(TES3MP::weatherReplicationCapability());
        if (worldTime)
            capabilities.push_back(TES3MP::worldTimeReplicationCapability());
        if (waitRest)
            capabilities.push_back(TES3MP::authoritativeWaitRestCapability());
        if (instantMagic)
        {
            capabilities.push_back(TES3MP::authoritativeInstantMagicCapability());
            capabilities.push_back(TES3MP::authoritativeTimedAreaMagicCapability());
        }
        std::ranges::sort(capabilities);
        auto client = std::get<TES3MP::CapabilityOffer>(TES3MP::CapabilityOffer::create(versions, capabilities, {}));
        auto server
            = std::get<TES3MP::CapabilityOffer>(TES3MP::CapabilityOffer::create(std::move(versions), capabilities, {}));
        auto negotiated = TES3MP::negotiateClientHello(TES3MP::ClientHello::fromOffer(std::move(client)), server);
        return std::get<TES3MP::ServerHello>(std::move(negotiated));
    }

    TES3MP::ReliableInteractiveObjectInterestBaseline interactiveObjectBaseline(TES3MP::SessionGeneration generation,
        std::uint64_t tick, std::uint64_t revision, std::optional<std::uint64_t> objectRevision = std::nullopt)
    {
        const std::array members{ TES3MP::InteractiveObjectInterestMember{
            *TES3MP::InteractiveObjectId::fromValue(101),
            *TES3MP::ObjectRevision::fromValue(objectRevision.value_or(revision)),
            TES3MP::DoorState::Open,
            TES3MP::LockState::Unlocked,
            TES3MP::TrapState::Disarmed,
        } };
        auto created = TES3MP::ReliableInteractiveObjectInterestBaseline::create(value<TES3MP::SessionId>(1),
            generation, value<TES3MP::ServerTick>(tick), value<TES3MP::CanonicalRevision>(revision), members);
        return std::get<TES3MP::ReliableInteractiveObjectInterestBaseline>(std::move(created));
    }

    TES3MP::InventoryBaselineHeader inventoryHeader(
        TES3MP::SessionGeneration generation, std::uint64_t tick, std::uint64_t revision)
    {
        return { value<TES3MP::SessionId>(1), generation, value<TES3MP::ServerTick>(tick),
            value<TES3MP::CanonicalRevision>(revision), 0, 1 };
    }

    TES3MP::ReliablePlayerInventoryBaseline playerInventoryBaseline(TES3MP::SessionGeneration generation,
        std::uint64_t tick, std::uint64_t revision, std::uint32_t chunkIndex = 0, std::uint32_t chunkCount = 1)
    {
        const std::array stacks{ TES3MP::CanonicalItemStack{
            value<TES3MP::ItemStackId>(10 + chunkIndex), value<TES3MP::ItemPrototypeId>(20), 2, 0, 0, std::nullopt } };
        auto header = inventoryHeader(generation, tick, revision);
        header.chunkIndex = chunkIndex;
        header.chunkCount = chunkCount;
        auto created = TES3MP::ReliablePlayerInventoryBaseline::create(
            header, value<TES3MP::PlayerId>(1), value<TES3MP::InventoryRevision>(revision), stacks, {});
        return std::get<TES3MP::ReliablePlayerInventoryBaseline>(std::move(created));
    }

    TES3MP::ReliableContainerInventoryBaseline containerInventoryBaseline(
        TES3MP::SessionGeneration generation, std::uint64_t tick, std::uint64_t revision)
    {
        const std::array stacks{ TES3MP::CanonicalItemStack{
            value<TES3MP::ItemStackId>(12), value<TES3MP::ItemPrototypeId>(20), 1, 0, 0, std::nullopt } };
        auto created = TES3MP::ReliableContainerInventoryBaseline::create(inventoryHeader(generation, tick, revision),
            value<TES3MP::ContainerId>(30), TES3MP::CellId::interior(value<TES3MP::CellSpaceId>(7)),
            TES3MP::Position3(10, 0, 0), value<TES3MP::ContainerRevision>(revision), 100, stacks);
        return std::get<TES3MP::ReliableContainerInventoryBaseline>(std::move(created));
    }

    TES3MP::ReliableGroundItemBaseline groundItemBaseline(
        TES3MP::SessionGeneration generation, std::uint64_t tick, std::uint64_t revision)
    {
        auto created = TES3MP::ReliableGroundItemBaseline::create(
            inventoryHeader(generation, tick, revision), TES3MP::CellId::interior(value<TES3MP::CellSpaceId>(7)), {});
        return std::get<TES3MP::ReliableGroundItemBaseline>(std::move(created));
    }

    TES3MP::LatestWinsEquipmentSnapshot equipmentSnapshot(
        TES3MP::SessionGeneration generation, std::uint64_t tick, std::uint64_t revision)
    {
        const std::array members{ TES3MP::PublicEquipmentMember{ value<TES3MP::PlayerId>(1) } };
        auto created = TES3MP::LatestWinsEquipmentSnapshot::create(value<TES3MP::SessionId>(1), generation,
            value<TES3MP::ServerTick>(tick), value<TES3MP::CanonicalRevision>(revision), members);
        return std::get<TES3MP::LatestWinsEquipmentSnapshot>(std::move(created));
    }

    TES3MP::LatestWinsCombatSnapshot combatSnapshot(
        TES3MP::SessionGeneration generation, std::uint64_t tick, std::uint64_t revision, float fatigue = 80.f)
    {
        const std::array actors{ TES3MP::ActorCombatSnapshot{
            value<TES3MP::ActorId>(1), TES3MP::CombatRevision::initial(), 25.f, 40.f, 30.f, 50.f, false } };
        std::array<TES3MP::CombatSkillSnapshot, TES3MP::ReplicatedCombatSkillCount> skills{};
        for (std::size_t index = 0; index < skills.size(); ++index)
            skills[index] = { static_cast<TES3MP::ReplicatedCombatSkill>(index), 20.f + index, 0.25f };
        auto created = TES3MP::LatestWinsCombatSnapshot::create(value<TES3MP::SessionId>(1), generation,
            value<TES3MP::ServerTick>(tick), value<TES3MP::CanonicalRevision>(revision), value<TES3MP::PlayerId>(1),
            TES3MP::CombatRevision::initial(), 100.f, 120.f, fatigue, 100.f, 60.f, 75.f, false, actors, skills);
        return std::get<TES3MP::LatestWinsCombatSnapshot>(std::move(created));
    }

    TES3MP::ReliableWeatherState weatherState(TES3MP::SessionGeneration generation, std::uint64_t tick,
        std::uint64_t canonicalRevision, std::uint64_t weatherRevision, bool baseline, std::uint64_t target = 2)
    {
        const std::array regions{ TES3MP::WeatherRegionSnapshot{ value<TES3MP::WeatherRegionId>(1),
            value<TES3MP::WeatherId>(1), value<TES3MP::WeatherId>(target), value<TES3MP::ServerTick>(5),
            value<TES3MP::ServerTick>(15), value<TES3MP::ServerTick>(25),
            value<TES3MP::WeatherRevision>(weatherRevision) } };
        const TES3MP::WeatherStateHeader header{ value<TES3MP::SessionId>(1), generation,
            value<TES3MP::ServerTick>(tick), value<TES3MP::CanonicalRevision>(canonicalRevision), 0, 1, baseline };
        return std::get<TES3MP::ReliableWeatherState>(TES3MP::ReliableWeatherState::create(header, regions));
    }

    TES3MP::ReliableWorldTimeState worldTimeState(
        TES3MP::SessionGeneration generation, std::uint64_t tick, bool baseline)
    {
        TES3MP::CanonicalWorldTimeState time;
        time.day = 30;
        time.month = 1;
        time.year = 427;
        time.millisecondsSinceMidnight = 45'000'000;
        time.timeScaleUnits = 30 * TES3MP::WorldTimeScaleUnitsPerOne;
        time.revision = value<TES3MP::WorldTimeRevision>(tick);
        time.lastChangeTick = value<TES3MP::ServerTick>(tick);
        time.lastAdvanceTick = value<TES3MP::ServerTick>(tick);
        return { value<TES3MP::SessionId>(1), generation, value<TES3MP::ServerTick>(tick),
            value<TES3MP::CanonicalRevision>(tick), time, baseline };
    }

    std::vector<std::byte> frame(
        TES3MP::MessageClass messageClass, TES3MP::MessageKind messageKind, std::span<const std::byte> payload)
    {
        return std::get<std::vector<std::byte>>(TES3MP::encodeProtocolFrame(messageClass, messageKind, payload));
    }

    TES3MP::AuthenticationAcceptedMessage accepted(std::byte marker,
        std::uint64_t lifetime = TES3MP::MinimumResumeTokenLifetimeMilliseconds, bool includePlayerCredential = false,
        TES3MP::CharacterLifecycle lifecycle = TES3MP::CharacterLifecycle::EstablishedCharacter)
    {
        std::array<std::byte, TES3MP::ResumeTokenBytes> bytes{};
        bytes.fill(marker);
        auto token = TES3MP::ResumeToken::create(bytes);
        std::optional<TES3MP::PlayerCredential> playerCredential;
        if (includePlayerCredential)
            playerCredential = TES3MP::PlayerCredential::create(bytes);
        return std::move(*TES3MP::AuthenticationAcceptedMessage::create(
            std::move(*token), lifetime, std::move(playerCredential), lifecycle));
    }

    TES3MP::CharacterProfile establishedCharacterProfile()
    {
        TES3MP::CharacterDerivedState derived;
        derived.attributes.fill(40);
        derived.skills.fill(5);
        auto profile = TES3MP::CharacterProfile::restore(TES3MP::CharacterLifecycle::EstablishedCharacter,
            TES3MP::CharacterCreationPhase::Complete, "Nerevar",
            TES3MP::CharacterAppearance{ value<TES3MP::RaceRecordId>(1), value<TES3MP::HeadRecordId>(2),
                value<TES3MP::HairRecordId>(3), TES3MP::CharacterSex::Male },
            TES3MP::CharacterClass{ value<TES3MP::ClassRecordId>(4) }, value<TES3MP::BirthsignRecordId>(5),
            std::move(derived), {}, value<TES3MP::CharacterProfileRevision>(6));
        return std::move(*profile);
    }

    class RecordingPlayerCredentialPersistence final : public TES3MP::OpenMWAdapter::PlayerCredentialPersistence
    {
    public:
        bool store(TES3MP::PlayerCredential credential) noexcept override
        {
            ++calls;
            return credential.copyTo(bytes);
        }
        std::size_t calls = 0;
        std::array<std::byte, TES3MP::PlayerCredentialBytes> bytes{};
    };

    TES3MP::LatestWinsSnapshot selfSnapshot(TES3MP::SessionGeneration generation, bool includeRemote = false,
        std::uint64_t canonicalRevision = 1, std::uint64_t serverTick = 1,
        std::optional<std::uint64_t> acknowledgedCommand = std::nullopt)
    {
        const auto session = value<TES3MP::SessionId>(1);
        const auto player = value<TES3MP::PlayerId>(1);
        const auto entity = value<TES3MP::EntityId>(1);
        const auto zero = TES3MP::Turn32::fromValue(0);
        std::vector entries{ TES3MP::SpatialEntitySnapshot(value<TES3MP::ServerTick>(serverTick), player, entity,
            value<TES3MP::AppearanceId>(1), TES3MP::EntityRevision::initial(), TES3MP::AuthorityEpoch::initial(),
            TES3MP::Transform(TES3MP::CellId::interior(value<TES3MP::CellSpaceId>(7)), TES3MP::Position3(0, 0, 0),
                TES3MP::Orientation3(zero, zero, zero)),
            TES3MP::LinearVelocity3(0, 0, 0)) };
        if (includeRemote)
            entries.push_back(TES3MP::SpatialEntitySnapshot(value<TES3MP::ServerTick>(serverTick),
                value<TES3MP::PlayerId>(2), value<TES3MP::EntityId>(2), value<TES3MP::AppearanceId>(1),
                TES3MP::EntityRevision::initial(), TES3MP::AuthorityEpoch::initial(),
                TES3MP::Transform(TES3MP::CellId::interior(value<TES3MP::CellSpaceId>(7)), TES3MP::Position3(0, 0, 0),
                    TES3MP::Orientation3(zero, zero, zero)),
                TES3MP::LinearVelocity3(0, 0, 0)));
        auto view = std::get<TES3MP::SpatialWorldView>(TES3MP::SpatialWorldView::create(entries));
        const auto acknowledgement
            = acknowledgedCommand ? std::optional(value<TES3MP::CommandSequence>(*acknowledgedCommand)) : std::nullopt;
        return TES3MP::LatestWinsSnapshot(TES3MP::LatestWinsSnapshotHeader(session, generation, player, entity,
                                              value<TES3MP::CanonicalRevision>(canonicalRevision), acknowledgement),
            std::move(view));
    }

    TES3MP::ReliableInterestBaseline selfBaseline(TES3MP::SessionGeneration generation, bool includeRemote = false,
        std::uint64_t canonicalRevision = 1, std::uint64_t serverTick = 1)
    {
        std::vector members{ TES3MP::InterestMember{ value<TES3MP::PlayerId>(1), value<TES3MP::EntityId>(1) } };
        if (includeRemote)
            members.push_back({ value<TES3MP::PlayerId>(2), value<TES3MP::EntityId>(2) });
        return std::get<TES3MP::ReliableInterestBaseline>(TES3MP::ReliableInterestBaseline::create(
            value<TES3MP::SessionId>(1), generation, value<TES3MP::CanonicalRevision>(canonicalRevision),
            value<TES3MP::CanonicalStateVersion>(canonicalRevision), value<TES3MP::ServerTick>(serverTick), members));
    }

    TES3MP::LatestWinsActorSnapshot actorSnapshot(
        TES3MP::SessionGeneration generation, std::uint64_t canonicalRevision, std::uint64_t serverTick)
    {
        const auto zero = TES3MP::Turn32::fromValue(0);
        const std::array entries{ TES3MP::ActorSpatialSnapshot(value<TES3MP::ServerTick>(serverTick),
            value<TES3MP::ActorId>(1), value<TES3MP::EntityId>(9), value<TES3MP::ActorPrototypeId>(1),
            value<TES3MP::EntityRevision>(canonicalRevision), TES3MP::AuthorityEpoch::initial(),
            TES3MP::Transform(TES3MP::CellId::interior(value<TES3MP::CellSpaceId>(7)),
                TES3MP::Position3(static_cast<std::int64_t>(canonicalRevision), 0, 0),
                TES3MP::Orientation3(zero, zero, zero)),
            TES3MP::LinearVelocity3(1, 0, 0), TES3MP::ActorActivity::Wander) };
        auto view = std::get<TES3MP::ActorWorldView>(TES3MP::ActorWorldView::create(entries));
        return TES3MP::LatestWinsActorSnapshot(value<TES3MP::SessionId>(1), generation,
            value<TES3MP::ServerTick>(serverTick), value<TES3MP::CanonicalRevision>(canonicalRevision),
            std::move(view));
    }

    TES3MP::ReliableActorInterestBaseline actorBaseline(
        TES3MP::SessionGeneration generation, std::uint64_t canonicalRevision, std::uint64_t serverTick)
    {
        const std::array members{ TES3MP::ActorInterestMember{
            value<TES3MP::ActorId>(1), value<TES3MP::EntityId>(9), value<TES3MP::ActorPrototypeId>(1) } };
        return std::get<TES3MP::ReliableActorInterestBaseline>(
            TES3MP::ReliableActorInterestBaseline::create(value<TES3MP::SessionId>(1), generation,
                value<TES3MP::ServerTick>(serverTick), value<TES3MP::CanonicalRevision>(canonicalRevision), members));
    }

    class MotionMetrics final : public TES3MP::OpenMWAdapter::RemoteMotionMetricSink
    {
    public:
        TES3MP::ObservationResult tryRecord(TES3MP::OpenMWAdapter::RemoteMotionMetric metric) noexcept override
        {
            if (size == values.size())
            {
                ++dropped;
                return TES3MP::ObservationResult::Dropped;
            }
            values[size++] = metric;
            return TES3MP::ObservationResult::Accepted;
        }

        bool has(TES3MP::OpenMWAdapter::RemoteMotionMetricKey key) const
        {
            for (std::size_t index = 0; index < size; ++index)
                if (values[index]->key == key)
                    return true;
            return false;
        }

        std::size_t count(TES3MP::OpenMWAdapter::RemoteMotionMetricKey key) const
        {
            std::size_t result = 0;
            for (std::size_t index = 0; index < size; ++index)
                if (values[index]->key == key)
                    ++result;
            return result;
        }

        std::uint64_t maximum(TES3MP::OpenMWAdapter::RemoteMotionMetricKey key) const
        {
            std::uint64_t result = 0;
            for (std::size_t index = 0; index < size; ++index)
                if (values[index]->key == key)
                    result = std::max(result, values[index]->value);
            return result;
        }

        std::array<std::optional<TES3MP::OpenMWAdapter::RemoteMotionMetric>, 128> values{};
        std::size_t size = 0;
        std::size_t dropped = 0;
    };

    class DroppingMotionMetrics final : public TES3MP::OpenMWAdapter::RemoteMotionMetricSink
    {
    public:
        TES3MP::ObservationResult tryRecord(TES3MP::OpenMWAdapter::RemoteMotionMetric) noexcept override
        {
            return TES3MP::ObservationResult::Dropped;
        }
    };

    class Clock final : public TES3MP::MonotonicClock
    {
    public:
        TES3MP::MonotonicInstant now() const noexcept override
        {
            return TES3MP::MonotonicInstant::fromNanoseconds(nanoseconds);
        }

        std::uint64_t nanoseconds = 0;
    };

    class IdleTransport final : public TES3MP::TransportRuntime
    {
    public:
        TES3MP::TransportAdmission<TES3MP::ListenerId> startListener(const TES3MP::ListenerEndpoint&) override
        {
            return { TES3MP::TransportResult::NotReady, std::nullopt };
        }
        TES3MP::TransportResult stopListener(TES3MP::ListenerId) override { return TES3MP::TransportResult::NotReady; }
        TES3MP::TransportAdmission<TES3MP::ConnectAttemptId> connect(const TES3MP::ConnectionEndpoint&) override
        {
            if (acceptConnections)
            {
                pendingAttempt = value<TES3MP::ConnectAttemptId>(nextConnection);
                return { TES3MP::TransportResult::Accepted, pendingAttempt };
            }
            return { TES3MP::TransportResult::NotReady, std::nullopt };
        }
        TES3MP::TransportResult cancelConnect(TES3MP::ConnectAttemptId) override
        {
            return TES3MP::TransportResult::NotReady;
        }
        TES3MP::TransportResult send(
            TES3MP::TransportConnectionId, TES3MP::TransportChannel channel, std::span<const std::byte> bytes) override
        {
            sentChannel = channel;
            sent.assign(bytes.begin(), bytes.end());
            sentFrames.emplace_back(sent);
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportReceiveResult receive(
            TES3MP::TransportConnectionId, std::span<TES3MP::TransportMessage> output) override
        {
            const auto count = std::min(output.size(), inbound.size());
            for (std::size_t index = 0; index < count; ++index)
                output[index] = std::move(inbound[index]);
            inbound.erase(inbound.begin(), inbound.begin() + static_cast<std::ptrdiff_t>(count));
            return { acceptConnections ? TES3MP::TransportResult::Accepted : TES3MP::TransportResult::NotReady, count };
        }
        TES3MP::TransportResult close(TES3MP::TransportConnectionId, TES3MP::TransportCloseMode) override
        {
            return TES3MP::TransportResult::Accepted;
        }
        TES3MP::TransportPollResult poll(std::span<TES3MP::TransportEvent> output) override
        {
            if (failPoll)
                return { TES3MP::TransportResult::RuntimeFailed, 0 };
            if (pendingAttempt && !output.empty())
            {
                const auto connection = value<TES3MP::TransportConnectionId>(nextConnection++);
                output[0] = { TES3MP::TransportEventKind::ConnectSucceeded, TES3MP::TransportFailure::None,
                    std::nullopt, pendingAttempt, connection };
                pendingAttempt.reset();
                return { TES3MP::TransportResult::Accepted, 1 };
            }
            return { TES3MP::TransportResult::Accepted, 0 };
        }
        TES3MP::TransportResult shutdown() override { return TES3MP::TransportResult::Accepted; }

        bool failPoll = false;
        bool acceptConnections = false;
        std::uint64_t nextConnection = 1;
        std::optional<TES3MP::ConnectAttemptId> pendingAttempt;
        std::vector<TES3MP::TransportMessage> inbound;
        std::vector<std::byte> sent;
        std::vector<std::vector<std::byte>> sentFrames;
        std::optional<TES3MP::TransportChannel> sentChannel;

        void enqueue(TES3MP::MessageClass messageClass, TES3MP::MessageKind messageKind,
            std::span<const std::byte> payload, TES3MP::TransportChannel channel)
        {
            inbound.push_back({ channel, frame(messageClass, messageKind, payload) });
        }
    };

    class Input final : public TES3MP::OpenMWAdapter::SemanticInputProvider
    {
    public:
        TES3MP::OpenMWAdapter::CellTransitionCapture captureCellTransition() noexcept override
        {
            if (nextTransition)
            {
                auto val = *nextTransition;
                nextTransition.reset();
                return val;
            }
            return {};
        }
        std::optional<TES3MP::LocomotionIntent> sampleCurrentIntent() noexcept override
        {
            ++calls;
            return TES3MP::LocomotionIntent(
                TES3MP::LocomotionMode::Walk, TES3MP::Turn32::fromValue(0), TES3MP::LinearVelocity3(1, 2, 3));
        }
        std::optional<TES3MP::OpenMWAdapter::ObjectInteractionCapture> captureObjectInteraction() noexcept override
        {
            ++interactionCalls;
            if (nextInteraction)
            {
                auto val = std::move(nextInteraction);
                nextInteraction.reset();
                return val;
            }
            return std::nullopt;
        }
        std::optional<TES3MP::OpenMWAdapter::InventoryTransactionCapture>
        captureInventoryTransaction() noexcept override
        {
            ++inventoryCalls;
            if (!nextInventory)
                return std::nullopt;
            auto value = std::move(nextInventory);
            nextInventory.reset();
            return value;
        }
        std::optional<TES3MP::OpenMWAdapter::MeleeAttackCapture> captureMeleeAttack() noexcept override
        {
            ++meleeCalls;
            auto value = std::move(nextMelee);
            nextMelee.reset();
            return value;
        }
        std::optional<TES3MP::OpenMWAdapter::MagicUseCapture> captureMagicUse() noexcept override
        {
            ++magicCalls;
            auto value = std::move(nextMagic);
            nextMagic.reset();
            return value;
        }
        std::optional<TES3MP::DialogueChoiceId> mapDialogueChoice(int localChoice) const noexcept override
        {
            return localChoice == 7 ? TES3MP::DialogueChoiceId::fromValue(40) : std::nullopt;
        }
        void clearSessionState() noexcept override
        {
            ++clearCalls;
            nextInteraction.reset();
            nextInventory.reset();
            nextMelee.reset();
            nextMagic.reset();
        }
        unsigned calls = 0;
        unsigned interactionCalls = 0;
        unsigned inventoryCalls = 0;
        unsigned meleeCalls = 0;
        unsigned magicCalls = 0;
        unsigned clearCalls = 0;
        std::optional<TES3MP::OpenMWAdapter::CellTransitionCapture> nextTransition;
        std::optional<TES3MP::OpenMWAdapter::ObjectInteractionCapture> nextInteraction;
        std::optional<TES3MP::OpenMWAdapter::InventoryTransactionCapture> nextInventory;
        std::optional<TES3MP::OpenMWAdapter::MeleeAttackCapture> nextMelee;
        std::optional<TES3MP::OpenMWAdapter::MagicUseCapture> nextMagic;
    };

    class Presentation final : public TES3MP::OpenMWAdapter::PresentationProvider
    {
    public:
        std::vector<TES3MP::ReliablePersonalDialogue> personal;
        TES3MP::OpenMWAdapter::ProviderResult applyPersonalDialogue(
            const TES3MP::ReliablePersonalDialogue& view, TES3MP::MonotonicInstant) noexcept override
        {
            personal.push_back(view);
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        std::vector<TES3MP::ReliableAmbientBatch> ambient;
        TES3MP::OpenMWAdapter::ProviderResult applyAmbient(const TES3MP::ReliableAmbientBatch& batch,
            TES3MP::MonotonicInstant) noexcept override
        { ambient.push_back(batch); return TES3MP::OpenMWAdapter::ProviderResult::Accepted; }
        TES3MP::OpenMWAdapter::ProviderResult setPlayerAppearances(bool enabled,
            std::span<const TES3MP::PublicPlayerAppearance> appearances) noexcept override
        {
            characterBodies = enabled;
            publicAppearances.assign(appearances.begin(), appearances.end());
            appearanceConfigured = true;
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyAuthoritative(const TES3MP::LatestWinsSnapshot&,
            std::span<const TES3MP::ObservedPlayer> observed, bool allowLocalCellCorrection, TES3MP::MonotonicInstant,
            const std::optional<TES3MP::LocalLocomotionReconciliation>& reconciliation) noexcept override
        {
            ++calls;
            if (reconciliation)
                ++localReconciliations;
            appearanceBeforeMotion = appearanceConfigured;
            motionAppearances = publicAppearances;
            lastObservedPlayers = observed.size();
            lastAllowLocalCellCorrection = allowLocalCellCorrection;
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult advance(TES3MP::MonotonicInstant) noexcept override
        {
            ++advances;
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyVrPose(
            const TES3MP::ServerVrPoseSnapshot&, TES3MP::MonotonicInstant) noexcept override
        {
            ++poses;
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyActors(const TES3MP::LatestWinsActorSnapshot&,
            std::span<const TES3MP::ActorInterestMember>, TES3MP::MonotonicInstant) noexcept override
        {
            ++actors;
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyInteractiveObjects(
            const TES3MP::ReliableInteractiveObjectInterestBaseline& baseline,
            TES3MP::MonotonicInstant) noexcept override
        {
            ++interactiveObjects;
            for (const auto& member : baseline.members())
                objectRevisions.insert_or_assign(member.objectId, member.revision);
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyPublicEquipment(const TES3MP::LatestWinsEquipmentSnapshot& equipment,
            TES3MP::MonotonicInstant) noexcept override
        {
            ++publicEquipmentUpdates;
            lastPublicEquipment = equipment.members;
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyCharacterProfile(const TES3MP::CharacterProfile& profile,
            TES3MP::MonotonicInstant) noexcept override
        {
            ++profiles;
            installedProfile = profile;
            installationOrder.push_back(1);
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyInventory(const TES3MP::ReliablePlayerInventoryBaseline& player,
            std::span<const TES3MP::ReliableContainerInventoryBaseline> containers,
            const TES3MP::ReliableGroundItemBaseline& ground, const TES3MP::LatestWinsEquipmentSnapshot& equipment,
            TES3MP::MonotonicInstant) noexcept override
        {
            ++inventories;
            localItems = player.stacks.size();
            installationOrder.push_back(2);
            lastInventoryRevision = player.revision;
            lastContainerCount = containers.size();
            lastGroundCount = ground.items.size();
            lastGroundCell = ground.cell;
            lastEquipmentCount = equipment.members.size();
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyNativeDoors(const TES3MP::ReliableGroundItemBaseline& ground,
            TES3MP::MonotonicInstant) noexcept override
        {
            if (!ground.doors.empty()) doorAngles.push_back(ground.doors.front().angle);
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyCombat(const TES3MP::LatestWinsCombatSnapshot& snapshot,
            std::span<const TES3MP::ReliableCombatEventBatch> events, TES3MP::MonotonicInstant) noexcept override
        {
            ++combats;
            installationOrder.push_back(3);
            lastCombatFatigue = snapshot.selfFatigue();
            lastCombatEvents = events.size();
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyWeather(std::span<const TES3MP::WeatherRegionSnapshot> regions,
            TES3MP::ServerTick tick, TES3MP::MonotonicInstant) noexcept override
        {
            ++weathers;
            lastWeatherTick = tick;
            lastWeatherRegions.assign(regions.begin(), regions.end());
            return weatherResult;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyWorldTime(
            const TES3MP::ReliableWorldTimeState& state, TES3MP::MonotonicInstant) noexcept override
        {
            ++worldTimes;
            lastWorldTime = state;
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyQuestJournal(const TES3MP::QuestJournalCatalog& catalog,
            const TES3MP::CanonicalPlayerQuestJournalState& state, TES3MP::MonotonicInstant) noexcept override
        {
            ++questJournals;
            lastQuestCatalogSize = catalog.quests().size();
            lastQuestJournal = state;
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        std::optional<TES3MP::ObjectRevision> observedObjectRevision(
            TES3MP::InteractiveObjectId id) const noexcept override
        {
            auto it = objectRevisions.find(id);
            if (it != objectRevisions.end())
                return it->second;
            return std::nullopt;
        }
        TES3MP::OpenMWAdapter::ProviderResult applyVrPoseWeight(
            TES3MP::EntityId, TES3MP::AuthorityEpoch, double weight) noexcept override
        {
            ++poseFallbacks;
            lastPoseWeight = weight;
            return TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        }
        void clear() noexcept override
        {
            ++clears;
            objectRevisions.clear();
        }
        unsigned calls = 0;
        unsigned localReconciliations = 0;
        bool characterBodies = false, appearanceConfigured = false, appearanceBeforeMotion = false;
        std::vector<TES3MP::PublicPlayerAppearance> publicAppearances, motionAppearances;
        std::size_t lastObservedPlayers = 0;
        bool lastAllowLocalCellCorrection = false;
        unsigned advances = 0;
        unsigned clears = 0;
        unsigned poses = 0;
        unsigned actors = 0;
        unsigned interactiveObjects = 0;
        unsigned inventories = 0;
        unsigned profiles = 0;
        unsigned publicEquipmentUpdates = 0;
        std::vector<TES3MP::PublicEquipmentMember> lastPublicEquipment;
        size_t localItems = 2;
        std::optional<TES3MP::CharacterProfile> installedProfile;
        std::vector<int> installationOrder;
        std::vector<float> doorAngles;
        std::optional<TES3MP::CellId> lastGroundCell;
        unsigned combats = 0;
        unsigned questJournals = 0;
        unsigned weathers = 0;
        unsigned poseFallbacks = 0;
        double lastPoseWeight = 0.0;
        std::map<TES3MP::InteractiveObjectId, TES3MP::ObjectRevision> objectRevisions;
        std::optional<TES3MP::InventoryRevision> lastInventoryRevision;
        std::size_t lastContainerCount = 0;
        std::size_t lastGroundCount = 0;
        std::size_t lastEquipmentCount = 0;
        float lastCombatFatigue = 0.f;
        std::size_t lastCombatEvents = 0;
        std::size_t lastQuestCatalogSize = 0;
        std::optional<TES3MP::CanonicalPlayerQuestJournalState> lastQuestJournal;
        TES3MP::OpenMWAdapter::ProviderResult weatherResult = TES3MP::OpenMWAdapter::ProviderResult::Accepted;
        std::optional<TES3MP::ServerTick> lastWeatherTick;
        std::vector<TES3MP::WeatherRegionSnapshot> lastWeatherRegions;
        std::size_t worldTimes = 0;
        std::optional<TES3MP::ReliableWorldTimeState> lastWorldTime;
    };

    class PoseInput final : public TES3MP::OpenMWAdapter::VrPoseInputProvider
    {
    public:
        std::optional<TES3MP::OpenMWAdapter::LocalVrPose> sampleVrPose() noexcept override
        {
            ++calls;
            const auto offset = *TES3MP::VrPoseOffset3::create(1, 2, 3);
            const auto zero = TES3MP::Turn32::fromValue(0);
            return TES3MP::OpenMWAdapter::LocalVrPose{
                TES3MP::VrTrackedTransform(offset, TES3MP::Orientation3(zero, zero, zero)), std::nullopt, std::nullopt
            };
        }
        unsigned calls = 0;
    };

    class Status final : public TES3MP::OpenMWAdapter::ConnectionStatusProvider
    {
    public:
        void report(TES3MP::OpenMWAdapter::ConnectionStatus value) noexcept override
        {
            last = value;
            values.push_back(value);
        }
        std::optional<TES3MP::OpenMWAdapter::ConnectionStatus> last;
        std::vector<TES3MP::OpenMWAdapter::ConnectionStatus> values;
    };

    class DisconnectOnce final : public TES3MP::OpenMWAdapter::ConnectionControlProvider
    {
    public:
        bool disconnectRequested() noexcept override
        {
            if (!pending)
                return false;
            pending = false;
            return true;
        }
        std::optional<TES3MP::ResyncReason> resyncRequested() noexcept override
        {
            if (!resyncPending)
                return std::nullopt;
            resyncPending = false;
            return TES3MP::ResyncReason::LocalFeedGap;
        }
        void resyncCompleted() noexcept override { ++resyncCompletions; }
        TES3MP::OpenMWAdapter::ProviderResult advanceCharacterCreation(TES3MP::MonotonicInstant) noexcept override
        { ++characterControlCalls; return TES3MP::OpenMWAdapter::ProviderResult::Accepted; }
        unsigned characterControlCalls = 0;
        bool pending = true;
        bool resyncPending = false;
        unsigned resyncCompletions = 0;
    };

    class Coordinator final : public TES3MP::OpenMWAdapter::EngineCoordinator
    {
    public:
        void frame(float duration) noexcept override
        {
            ++calls;
            lastDuration = duration;
        }
        unsigned calls = 0;
        float lastDuration = 0;
    };
}

#define require(value) require(static_cast<bool>(value), __LINE__)

void teleportPresentation(bool pickupBarrier = false, bool doorProgress = false, bool delayedSnapshot = false,
    bool bodyProgress = false, bool respawnProgress = false, bool staleInventory = false, int ambientProgress = 0,
    int personalProgress = 0, bool snapshotPublications = false)
{
    using namespace TES3MP;
    using namespace TES3MP::OpenMWAdapter;

    Input input; Presentation presentation; Status status;
    auto transport = std::make_unique<IdleTransport>();
    auto* wire = transport.get(); wire->acceptConnections = true;
    auto clock = std::make_unique<Clock>();
    auto* clockObserver = clock.get();
    const auto endpoint = *ConnectionEndpoint::create("127.0.0.1", 25560);
    const auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
    const auto outbound = *OutboundQueuePolicy::create(64, 512 * 1024, 8, 4, 8, 1, 4, 1, 8, 250);
    const ReconnectConfiguration reconnect{endpoint, timeouts, outbound, testContentManifestId()};
    auto runtime = std::get<std::unique_ptr<ClientSessionRuntime>>(
        ClientSessionRuntime::create(*transport, *clock, timeouts, SessionGeneration::initial(), outbound));
    auto* runtimeObserver = runtime.get();
    std::vector capabilities{inventoryReplicationCapability()};
    if (ambientProgress && ambientProgress != 4) capabilities.push_back(ambientPresentationCapability());
    if (personalProgress && personalProgress != 4)
        capabilities.push_back(personalDialogueCapability());
    if (bodyProgress) capabilities.push_back(playerAppearanceCapability());
    if (respawnProgress || snapshotPublications)
        for (const auto cap : {combatReplicationCapability(), playerLifeReplicationCapability(), playerRespawnCapability()})
            capabilities.push_back(cap);
    auto offer = std::get<CapabilityOffer>(CapabilityOffer::create(
        std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1,2,2)), capabilities, {}));
    const std::array passwordBytes{std::byte{1}};
    require(runtime->start(endpoint, ClientHello::fromOffer(std::move(offer)),
        AuthenticationRequest::join(*AuthenticationMaterial::create(passwordBytes))) == HeadlessClientResult::Accepted);
    auto coordinator = makeCoordinator(std::move(transport), std::move(clock), std::move(runtime),
        reconnect, input, presentation, status);
    coordinator->frame(.01f);
    wire->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
        encodeServerHello(
            serverHello(false, false, false, true, respawnProgress || snapshotPublications, 2, false, false, false, false, false, bodyProgress,
                respawnProgress || snapshotPublications, ambientProgress && ambientProgress != 4, personalProgress && personalProgress != 4)),
        TransportChannel::ReliableOrdered);
    coordinator->frame(.01f);
    wire->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(accepted(std::byte{7})), TransportChannel::ReliableOrdered);
    const auto generation = SessionGeneration::initial();
    const auto first = CellId::interior(value<CellSpaceId>(7)), second = CellId::interior(value<CellSpaceId>(8));
    const auto sendSpatial = [&](uint64_t revision, CellId cell, uint64_t epoch = 0) {
        wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
            encodeReliableInterestBaseline(selfBaseline(generation, false, revision, revision)), TransportChannel::ReliableOrdered);
        const auto original = selfSnapshot(generation, false, revision, revision);
        const auto& self = original.view().entries()[0];
        const std::array entries{SpatialEntitySnapshot(self.serverTick(), self.playerId(), self.entityId(), self.appearanceId(),
            value<EntityRevision>(revision), value<AuthorityEpoch>(epoch ? epoch : pickupBarrier ? 1 : revision), Transform(cell, Position3(32 * 1024, 0, 0),
                self.transform().orientation()), LinearVelocity3(0,0,0))};
        wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
            encodeLatestWinsSnapshot(LatestWinsSnapshot(original.header(), std::get<SpatialWorldView>(SpatialWorldView::create(entries)))),
            TransportChannel::LatestWins);
    };
    const auto sendInventory = [&](uint64_t revision, CellId cell, uint64_t sampledTick = 0) {
        const auto tick = sampledTick ? sampledTick : revision;
        wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePlayerInventoryBaseline,
            encodeReliablePlayerInventoryBaseline(playerInventoryBaseline(generation, tick, revision)), TransportChannel::ReliableOrdered);
        if (staleInventory)
        {
            auto container = containerInventoryBaseline(generation, tick, revision);
            container.cell = cell;
            wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableContainerInventoryBaseline,
                encodeReliableContainerInventoryBaseline(container), TransportChannel::ReliableOrdered);
        }
        auto ground = groundItemBaseline(generation, tick, revision);
        ground.cell = cell; ground.nativeWorld = true; ground.teleportDoors = {(uint64_t(1) << 63) | revision};
        wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableGroundItemBaseline,
            encodeReliableGroundItemBaseline(ground), TransportChannel::ReliableOrdered);
        wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsEquipmentSnapshot,
            encodeLatestWinsEquipmentSnapshot(equipmentSnapshot(generation, tick, revision)), TransportChannel::LatestWins);
    };
    sendSpatial(1, first); sendInventory(1, first); coordinator->frame(.01f);
    require(presentation.inventories == 1 && presentation.lastGroundCell == first);
    if (personalProgress)
    {
        ReliablePersonalDialogue view{ value<SessionId>(1), generation, value<ServerTick>(2),
            value<CanonicalRevision>(2) };
        view.story = 71;
        view.topics = { "arbitrary topic" };
        const auto send = [&] {
            wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePersonalDialogue,
                encodeReliablePersonalDialogue(view), TransportChannel::ReliableOrdered);
            coordinator->frame(.01f);
        };
        if (personalProgress == 4)
        {
            const auto clears = presentation.clears;
            send();
            require(presentation.personal.empty() && presentation.clears > clears);
            return;
        }
        send();
        require(presentation.personal.size() == 1 && coordinator->ownsPersonalDialogue());
        send();
        require(presentation.personal.size() == 1);
        view.revision = 1;
        view.command = 8;
        view.speaker = 41;
        view.life = 3;
        view.topic = "arbitrary topic";
        view.response = "Committed passage.";
        view.choices = { { "Proceed", 7 } };
        view.quests = { { "quest", 10, false } };
        view.entries = { { "quest", "info", "Committed for Ada ^PCName", 42, 0, 1 } };
        view.serverTick = value<ServerTick>(3);
        view.canonicalRevision = value<CanonicalRevision>(3);
        send();
        require(presentation.personal.size() == 2 && presentation.personal.back().response == "Committed passage.");
        require(coordinator->personalDialogue().front().response.empty()
            && coordinator->personalDialogue().front().choices.size() == 1
            && coordinator->personalDialogue().front().entries == view.entries);
        send();
        require(presentation.personal.size() == 2);
        view.serverTick = value<ServerTick>(4);
        view.canonicalRevision = value<CanonicalRevision>(4);
        send();
        require(presentation.personal.size() == 3 && presentation.personal.back().response.empty()
            && presentation.personal.back().messages.empty() && presentation.personal.back().entries == view.entries);
        if (personalProgress == 5)
        {
            const auto speaker = std::pair{ uint64_t(41), uint64_t(3) };
            const auto submit = [&] { return coordinator->submitPersonalDialogue(71, speaker, "arbitrary topic", 7); };
            const auto lastRequest = [&] {
                std::optional<ClientDialogueIntent> request;
                for (const auto& bytes : wire->sentFrames)
                {
                    const auto frame = decodeProtocolFrame(bytes);
                    const auto* decoded = std::get_if<DecodedFrame>(&frame);
                    if (decoded && decoded->messageKind() == MessageKind::ClientDialogueIntent)
                        request = decodeClientDialogueIntent(decoded->payload());
                }
                require(request.has_value());
                return *request;
            };
            require(submit());
            require(coordinator->hasPendingPersonalDialogue());
            coordinator->frame(.01f);
            const auto firstRequest = lastRequest();
            const auto own = view;
            // A recovered receipt can reuse a new process's command ID. Its
            // unchanged revision must not cancel the still-pending occurrence.
            view.command = firstRequest.commandId.value();
            view.serverTick = value<ServerTick>(5);
            view.canonicalRevision = value<CanonicalRevision>(5);
            send();
            require(coordinator->hasPendingPersonalDialogue() && !submit());
            view.story = 72;
            view.revision = 9;
            view.command = 999;
            view.serverTick = value<ServerTick>(5);
            view.canonicalRevision = value<CanonicalRevision>(5);
            send();
            require(coordinator->hasPendingPersonalDialogue() && !submit()); // Another story's progression cannot release this request.
            view = own;
            view.revision = 2;
            view.command = firstRequest.commandId.value();
            view.serverTick = value<ServerTick>(6);
            view.canonicalRevision = value<CanonicalRevision>(6);
            view.response.clear();
            send();
            require(!coordinator->hasPendingPersonalDialogue() && submit());
            require(coordinator->hasPendingPersonalDialogue());
            coordinator->frame(.01f);
            const auto retried = lastRequest();
            require(retried.intent.revision == 2 && retried.commandId != firstRequest.commandId);
            // Rejected commands finalize via acknowledgement plus a matching owned view.
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
                encodeLatestWinsSnapshot(selfSnapshot(generation, false, 7, 7, retried.commandSequence.value())),
                TransportChannel::LatestWins);
            const auto receipt = view;
            view.story = 72;
            view.revision = 10;
            view.command = 1000;
            view.serverTick = value<ServerTick>(7);
            view.canonicalRevision = value<CanonicalRevision>(7);
            send();
            require(coordinator->hasPendingPersonalDialogue() && !submit());
            view = receipt;
            view.serverTick = value<ServerTick>(7);
            view.canonicalRevision = value<CanonicalRevision>(7);
            send();
            require(!coordinator->hasPendingPersonalDialogue() && submit());
            // Out-of-order rejection: feedback arrives before the acking snapshot (and snapshot advances past it).
            coordinator->frame(.01f);
            const auto outOfOrder = lastRequest();
            view = receipt;
            view.serverTick = value<ServerTick>(8);
            view.canonicalRevision = value<CanonicalRevision>(8);
            send();
            require(coordinator->hasPendingPersonalDialogue());
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
                encodeLatestWinsSnapshot(selfSnapshot(generation, false, 9, 9, outOfOrder.commandSequence.value())),
                TransportChannel::LatestWins);
            coordinator->frame(.01f);
            require(!coordinator->hasPendingPersonalDialogue());
            // Dialogue open/close lifecycle notifications send ClientDialogueIntent without blocking mPendingPersonal.
            require(coordinator->openPersonalDialogue(speaker) && !coordinator->hasPendingPersonalDialogue());
            clockObserver->nanoseconds += 300'000'000;
            coordinator->frame(.01f);
            const auto openedReq = lastRequest();
            require(openedReq.intent.speaker == speaker.first && openedReq.intent.life == speaker.second
                && openedReq.intent.topic == StockDialogueOpen && openedReq.intent.choice == -1);
            require(coordinator->closePersonalDialogue(speaker) && !coordinator->hasPendingPersonalDialogue());
            clockObserver->nanoseconds += 300'000'000;
            coordinator->frame(.01f);
            const auto closedReq = lastRequest();
            require(closedReq.intent.speaker == speaker.first && closedReq.intent.life == speaker.second
                && closedReq.intent.topic == StockDialogueClose && closedReq.intent.choice == -1);
            // Party command wire submission: sends ClientPartyCommand, blocks duplicate while pending,
            // releases on higher partyRevision, and also releases on ack + same-revision rejection view.
            const auto lastPartyRequest = [&] {
                std::optional<ClientPartyCommand> request;
                for (const auto& bytes : wire->sentFrames)
                {
                    const auto frame = decodeProtocolFrame(bytes);
                    const auto* decoded = std::get_if<DecodedFrame>(&frame);
                    if (decoded && decoded->messageKind() == MessageKind::ClientPartyCommand)
                        request = decodeClientPartyCommand(decoded->payload());
                }
                require(request.has_value());
                return *request;
            };
            const PartyIntent enrollIntent{ 71, 501, 1, 1, PartyCommandKind::Enroll, false };
            require(coordinator->submitPartyCommand(enrollIntent));
            require(!coordinator->submitPartyCommand(enrollIntent)); // Pending blocks duplicate.
            clockObserver->nanoseconds += 300'000'000;
            coordinator->frame(.01f);
            const auto firstParty = lastPartyRequest();
            require(firstParty.intent == enrollIntent);
            view.encounter = DialogueEncounterStatus{ 41, 3, 0, 0, 0, "fargoth", 501, 1, 1, 1, 1, false, false };
            view.serverTick = value<ServerTick>(10);
            view.canonicalRevision = value<CanonicalRevision>(10);
            send();
            const PartyIntent dissolveIntent{ 71, 0, 0, 0, PartyCommandKind::Dissolve, false };
            require(coordinator->submitPartyCommand(dissolveIntent));
            clockObserver->nanoseconds += 300'000'000;
            coordinator->frame(.01f);
            const auto secondParty = lastPartyRequest();
            require(secondParty.intent == dissolveIntent);
            // Rejection path: snapshot ack + unchanged partyRevision still clears pending party command.
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
                encodeLatestWinsSnapshot(selfSnapshot(generation, false, 11, 11, secondParty.commandSequence.value())),
                TransportChannel::LatestWins);
            view.serverTick = value<ServerTick>(11);
            view.canonicalRevision = value<CanonicalRevision>(11);
            send();
            require(coordinator->submitPartyCommand(dissolveIntent));
            return;
        }
        const auto queued = runtimeObserver->queueDialogueIntent({ 71, 41, 3, 1, "arbitrary topic", 7 });
        require(queued.result == ClientRuntimeResult::Accepted
            && runtimeObserver->flushOutbound() == ClientRuntimeResult::Accepted);
        auto frame = decodeProtocolFrame(wire->sentFrames.back());
        const auto* decoded = std::get_if<DecodedFrame>(&frame);
        require(decoded && decoded->messageKind() == MessageKind::ClientDialogueIntent);
        const auto request = decodeClientDialogueIntent(decoded->payload());
        require(request && request->intent.story == 71 && request->intent.choice == 7);
        const auto clears = presentation.clears;
        if (personalProgress == 2)
            view.targetSessionId = value<SessionId>(2);
        else if (personalProgress == 3)
            view.targetSessionGeneration = value<SessionGeneration>(2);
        else
            view.response = "Conflicting same-tick response.";
        send();
        require(presentation.personal.size() == 3 && presentation.clears > clears);
        return;
    }
    if (ambientProgress)
    {
        ReliableAmbientBatch batch{value<SessionId>(1), generation, value<ServerTick>(2),
            value<CanonicalRevision>(2), 40, "arbitrary_ambient_42", {"The bell rings.", ""}};
        const auto send = [&] { wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableAmbientBatch,
            encodeReliableAmbientBatch(batch), TransportChannel::ReliableOrdered); coordinator->frame(.01f); };
        if (ambientProgress == 4)
        {
            const auto clears = presentation.clears;
            send(); require(presentation.ambient.empty() && presentation.clears > clears);
            return;
        }
        send(); require(presentation.ambient.size() == 1 && presentation.ambient.back() == batch);
        send(); require(presentation.ambient.size() == 1);
        batch.invocation = 39; send(); require(presentation.ambient.size() == 1);
        batch.invocation = 41; batch.serverTick = value<ServerTick>(3); batch.canonicalRevision = value<CanonicalRevision>(3);
        send(); require(presentation.ambient.size() == 2);
        sendSpatial(4, second); sendInventory(4, second); coordinator->frame(.01f);
        require(presentation.ambient.size() == 2);
        send(); require(presentation.ambient.size() == 2);
        const auto clears = presentation.clears;
        if (ambientProgress == 2) batch.targetSessionId = value<SessionId>(2);
        else if (ambientProgress == 3) batch.targetSessionGeneration = value<SessionGeneration>(2);
        else batch.messages = {"contradiction"};
        send(); require(presentation.ambient.size() == 2);
        require(presentation.clears > clears);
        return;
    }
    if (staleInventory)
    {
        sendSpatial(2, second); coordinator->frame(.01f);
        sendInventory(2, second); coordinator->frame(.01f);
        require(presentation.inventories == 2 && presentation.lastGroundCell == second);
        sendInventory(1, first); coordinator->frame(.01f);
        require(presentation.inventories == 2 && presentation.lastGroundCell == second
            && coordinator->multiplayerState() == MultiplayerState::Ready);
        sendSpatial(3, first); coordinator->frame(.01f);
        sendInventory(3, first); coordinator->frame(.01f);
        require(presentation.inventories == 3 && presentation.lastGroundCell == first
            && coordinator->multiplayerState() == MultiplayerState::Ready);
        sendInventory(3, first, 4); coordinator->frame(.01f);
        require(presentation.lastGroundCell == first && coordinator->multiplayerState() == MultiplayerState::Ready);
        auto& session = runtimeObserver->session();
        const auto player = *session.stateMachine().confirmedPlayerInventoryBaseline();
        const auto container = session.stateMachine().confirmedContainerInventoryBaselines()[0];
        const auto ground = *session.stateMachine().confirmedGroundItemBaseline();
        auto sampledPlayer = player; sampledPlayer.header.serverTick = value<ServerTick>(5);
        auto sampledContainer = container; sampledContainer.header.serverTick = value<ServerTick>(5);
        auto sampledGround = ground; sampledGround.header.serverTick = value<ServerTick>(5);
        require(session.receiveReliablePlayerInventoryBaseline(sampledPlayer) == InventoryReplicationReceiveResult::IdenticalDuplicate);
        require(session.receiveReliableContainerInventoryBaseline(sampledContainer) == InventoryReplicationReceiveResult::IdenticalDuplicate);
        require(session.receiveReliableGroundItemBaseline(sampledGround) == InventoryReplicationReceiveResult::IdenticalDuplicate);
        ++sampledPlayer.stacks[0].count;
        ++sampledContainer.capacityWeight;
        sampledGround.teleportDoors[0] = (uint64_t(1) << 63) | 99;
        require(session.receiveReliablePlayerInventoryBaseline(sampledPlayer) == InventoryReplicationReceiveResult::ContradictorySameTick);
        require(session.receiveReliableContainerInventoryBaseline(sampledContainer) == InventoryReplicationReceiveResult::ContradictorySameTick);
        require(session.receiveReliableGroundItemBaseline(sampledGround) == InventoryReplicationReceiveResult::ContradictorySameTick);
        require(*session.stateMachine().confirmedPlayerInventoryBaseline() == player
            && session.stateMachine().confirmedContainerInventoryBaselines()[0] == container
            && *session.stateMachine().confirmedGroundItemBaseline() == ground);
        std::cout << "PASS inventory-stale-baselines: stale/resampled images retain the destination; changed same-revision contents reject atomically\n";
        return;
    }
    if (snapshotPublications)
    {
        auto& session = runtimeObserver->session();
        const auto committed = *session.stateMachine().confirmedSnapshot();
        const auto resample = [&](bool changePosition) {
            std::vector<SpatialEntitySnapshot> entries;
            for (const auto& entry : committed.view().entries())
                entries.emplace_back(value<ServerTick>(9), entry.playerId(), entry.entityId(), entry.appearanceId(),
                    entry.entityRevision(), entry.authorityEpoch(),
                    changePosition ? Transform(entry.transform().cell(), Position3(0, 0, 0), entry.transform().orientation())
                                   : entry.transform(),
                    entry.linearVelocity(), entry.locomotionMode());
            return LatestWinsSnapshot(committed.header(), std::get<SpatialWorldView>(SpatialWorldView::create(entries)),
                committed.playerPhysics());
        };
        require(session.receiveLatestWinsSnapshot(resample(false)) == LatestWinsSnapshotReceiveResult::IdenticalDuplicate);
        require(session.receiveLatestWinsSnapshot(resample(true)) == LatestWinsSnapshotReceiveResult::ContradictorySameTick);
        require(*session.stateMachine().confirmedSnapshot() == committed);
        const auto send = [&](uint64_t tick, uint64_t revision, float fatigue = 80.f) {
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsCombatSnapshot,
                encodeLatestWinsCombatSnapshot(combatSnapshot(generation, tick, revision, fatigue)), TransportChannel::LatestWins);
            coordinator->frame(.01f);
        };
        send(2, 2);
        send(2, 3, 70.f); // Join/resume and the next commit can share a tick.
        require(runtimeObserver->confirmedCombatSnapshot() == combatSnapshot(generation, 2, 3, 70.f));
        send(2, 3, 70.f);
        send(2, 2);
        require(runtimeObserver->confirmedCombatSnapshot() == combatSnapshot(generation, 2, 3, 70.f));
        send(3, 3, 60.f); // A simulation tick can retain the canonical revision.
        send(2, 4);
        require(runtimeObserver->confirmedCombatSnapshot() == combatSnapshot(generation, 3, 3, 60.f));
        const auto clears = presentation.clears;
        send(3, 3, 50.f); // The same publication still cannot contradict itself.
        require(presentation.clears > clears);
        std::cout << "PASS snapshot-publications: movement resamples; same-tick newer revisions; advancing ticks; stale/contradictory contents reject\n";
        return;
    }
    if (respawnProgress)
    {
        const auto sendCombat = [&](uint64_t tick, bool dead, uint64_t life) {
            ActorPresentationSnapshot body; body.kind = 1; body.id = 1; body.life = life; body.dead = dead;
            std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
            for (size_t i = 0; i < skills.size(); ++i) skills[i].skill = static_cast<ReplicatedCombatSkill>(i);
            auto created = LatestWinsCombatSnapshot::create(value<SessionId>(1), generation, value<ServerTick>(tick),
                value<CanonicalRevision>(tick), value<PlayerId>(1), value<CombatRevision>(tick),
                dead ? 0.f : 100.f, 100.f, 100.f, 100.f, 100.f, 100.f, dead, {}, skills, {}, {}, {}, {}, std::span(&body, 1));
            require(std::holds_alternative<LatestWinsCombatSnapshot>(created));
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsCombatSnapshot,
                encodeLatestWinsCombatSnapshot(std::get<LatestWinsCombatSnapshot>(created)), TransportChannel::LatestWins);
            coordinator->frame(.01f);
        };
        require(coordinator->ownsPlayerLives() && !coordinator->canRespawn() && !coordinator->submitRespawn());
        sendCombat(2, false, 1);
        require(!coordinator->canRespawn());
        sendCombat(3, true, 1);
        require(coordinator->canRespawn() && coordinator->submitRespawn()
            && !coordinator->canRespawn() && !coordinator->submitRespawn());
        coordinator->frame(.01f);
        std::optional<CommandSequence> sequence;
        for (const auto& sent : wire->sentFrames)
        {
            const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(sent));
            if (frame.messageKind() != MessageKind::ReliableOperation) continue;
            const auto operation = std::get<ReliableOperation>(decodeReliableOperation(frame.payload()));
            if (const auto* request = std::get_if<PlayerRespawnRequest>(&operation.body()))
            {
                require(request->life == 1 && !sequence);
                sequence = operation.header().commandHeader().commandSequence();
            }
        }
        require(sequence);
        // An acknowledged rejection makes the button available for retry.
        wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
            encodeLatestWinsSnapshot(selfSnapshot(generation, false, 4, 4, sequence->value())), TransportChannel::LatestWins);
        coordinator->frame(.01f);
        require(coordinator->canRespawn());
        sendCombat(5, false, 2);
        require(!coordinator->canRespawn() && !coordinator->submitRespawn());
        std::cout << "PASS player-respawn: dead life request; duplicate clicks gated; rejected ack retries; revival disables\n";
        return;
    }
    if (bodyProgress)
    {
        const auto installedInventories = presentation.inventories;
        // A newer private image with missing ground delivery must not block
        // equip, replacement, unequip or breakage on the public lane.
        wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePlayerInventoryBaseline,
            encodeReliablePlayerInventoryBaseline(playerInventoryBaseline(generation, 2, 2)), TransportChannel::ReliableOrdered);
        coordinator->frame(.01f);
        const auto sendBodies = [&](uint64_t revision, std::span<const PublicPlayerAppearance> bodies) {
            auto equipment = equipmentSnapshot(generation, revision, revision);
            equipment.characterBodies = true;
            equipment.appearances.assign(bodies.begin(), bodies.end());
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsEquipmentSnapshot,
                encodeLatestWinsEquipmentSnapshot(equipment), TransportChannel::LatestWins);
        };
        sendBodies(2, {}); coordinator->frame(.01f);
        require(presentation.characterBodies && presentation.publicAppearances.empty() && presentation.appearanceBeforeMotion);
        const std::array bodies{PublicPlayerAppearance{value<PlayerId>(1),
            {value<RaceRecordId>(10), value<HeadRecordId>(11), value<HairRecordId>(12), CharacterSex::Female}}};
        sendBodies(3, bodies); coordinator->frame(.01f);
        require(presentation.publicAppearances == std::vector(bodies.begin(), bodies.end())
            && presentation.motionAppearances == presentation.publicAppearances && presentation.appearanceBeforeMotion);
        sendBodies(2, {}); coordinator->frame(.01f);
        require(presentation.publicAppearances == std::vector(bodies.begin(), bodies.end()));
        // Identical retry is idempotent; a newer empty membership removes the body.
        sendBodies(3, bodies); coordinator->frame(.01f);
        require(presentation.publicAppearances == std::vector(bodies.begin(), bodies.end()));
        sendBodies(4, {}); coordinator->frame(.01f);
        require(presentation.characterBodies && presentation.publicAppearances.empty()
            && presentation.motionAppearances.empty() && coordinator->multiplayerState() == MultiplayerState::Ready);
        const auto sendOutfit = [&](uint64_t revision, std::optional<uint64_t> item) {
            auto gear = equipmentSnapshot(generation, revision, revision);
            gear.characterBodies = true; gear.appearances.assign(bodies.begin(), bodies.end());
            gear.members.front().slots = {};
            if (item) gear.members.front().slots[3] = value<ItemPrototypeId>(*item);
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsEquipmentSnapshot,
                encodeLatestWinsEquipmentSnapshot(gear), TransportChannel::LatestWins);
            coordinator->frame(.01f);
        };
        for (const auto [revision, item] : {std::pair{5u, std::optional<uint64_t>(1)},
                std::pair{6u, std::optional<uint64_t>(2)}, std::pair{7u, std::optional<uint64_t>{}},
                std::pair{8u, std::optional<uint64_t>(1)}, std::pair{9u, std::optional<uint64_t>{}}})
        {
            const auto before = presentation.publicEquipmentUpdates;
            const auto reconcilesBefore = presentation.localReconciliations;
            sendOutfit(revision, item);
            require(presentation.publicEquipmentUpdates > before && presentation.inventories == installedInventories);
            require(presentation.localReconciliations == reconcilesBefore);
            require(presentation.lastPublicEquipment.front().slots[3]
                == (item ? std::optional(value<ItemPrototypeId>(*item)) : std::nullopt));
        }
        const auto updates = presentation.publicEquipmentUpdates;
        sendOutfit(8, 1);
        require(presentation.publicEquipmentUpdates == updates && !presentation.lastPublicEquipment.front().slots[3]);
        std::cout << "PASS player-appearances: public outfits with incomplete private lanes; equip/replace/unequip/break; membership before motion; stale/retry safe\n";
        return;
    }
    if (doorProgress)
    {
        const auto sendDoor = [&](uint64_t revision, CellId cell, float angle, uint8_t direction, bool blocked) {
            auto ground = groundItemBaseline(generation, revision, revision);
            ground.cell = cell;
            ground.nativeWorld = true;
            ground.doors = {{(uint64_t(1) << 63) | 50, 2, angle, 1.f / 30.f, direction, blocked}};
            wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableGroundItemBaseline,
                encodeReliableGroundItemBaseline(ground), TransportChannel::ReliableOrdered);
        };
        // Each committed angle arrives while the inventory/equipment and
        // movement lanes are still on an older revision. Never wait until idle.
        for (uint64_t revision = 2; revision <= 5; ++revision)
        {
            const float angle = float(revision - 1) * .1f;
            sendDoor(revision, first, angle, 1, false);
            coordinator->frame(.01f);
            require(!presentation.doorAngles.empty() && presentation.doorAngles.back() == angle);
            require(presentation.inventories == 1);
        }
        sendDoor(6, first, .4f, 1, true); coordinator->frame(.01f);
        sendDoor(7, first, .3f, 2, false); coordinator->frame(.01f);
        require(presentation.doorAngles.back() == .3f);
        const auto beforeTransition = presentation.doorAngles.size();
        sendDoor(8, second, .2f, 2, false); coordinator->frame(.01f);
        require(presentation.doorAngles.size() == beforeTransition);
        sendSpatial(8, second); coordinator->frame(.01f);
        require(presentation.doorAngles.back() == .2f);
        // An old cell cannot overwrite the destination's door presentation.
        const auto inDestination = presentation.doorAngles.size();
        sendDoor(9, first, .1f, 2, false); coordinator->frame(.01f);
        require(presentation.doorAngles.size() == inDestination);
        require(coordinator->multiplayerState() == MultiplayerState::Ready);
        std::cout << "PASS native-door-presentation: moving/blocked/reversed angles without inventory lane agreement; cell transitions guarded\n";
        return;
    }
    if (pickupBarrier)
    {
        // Reliable inventory and ground updates can span frames. Picking up
        // during that gap must retain the proposal instead of closing transport.
        wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePlayerInventoryBaseline,
            encodeReliablePlayerInventoryBaseline(playerInventoryBaseline(generation, 2, 2)),
            TransportChannel::ReliableOrdered);
        input.nextInventory = InventoryTransactionCapture{ .kind = InventoryTransactionKind::PickupItem,
            .prototypeId = value<ItemPrototypeId>(20), .stackId = value<ItemStackId>(12), .count = 1,
            .expectedInventoryRevision = value<InventoryRevision>(1), .interactionOrigin = Position3(0, 0, 0),
            .expectedWorldItemRevision = value<WorldItemRevision>(1) };
        const auto sentBeforePickup = wire->sentFrames.size();
        coordinator->frame(.01f);
        require(input.nextInventory && status.last != ConnectionStatus::TransportFailed);
        require(presentation.inventories == 1);
        sendSpatial(2, first); sendInventory(2, first); coordinator->frame(.01f);
        require(!input.nextInventory && status.last != ConnectionStatus::TransportFailed);
        require(presentation.inventories == 2);
        unsigned pickups = 0;
        for (size_t i = sentBeforePickup; i < wire->sentFrames.size(); ++i)
        {
            const auto frame = std::get<DecodedFrame>(decodeProtocolFrame(wire->sentFrames[i]));
            if (frame.messageKind() != MessageKind::ClientInventoryTransactionCommand) continue;
            const auto command = std::get<ClientInventoryTransactionCommand>(decodeClientInventoryTransactionCommand(frame.payload()));
            require(command.kind == InventoryTransactionKind::PickupItem
                && command.expectedInventoryRevision == value<InventoryRevision>(1)
                && command.expectedWorldItemRevision == value<WorldItemRevision>(1));
            ++pickups;
        }
        require(pickups == 1);
        std::cout << "PASS inventory-pickup-barrier: partial updates defer one revision-bound pickup\n";
        return;
    }
    if (delayedSnapshot)
    {
        sendInventory(2, second); coordinator->frame(.01f);
        require(presentation.inventories == 1);
        const auto sent = wire->sentFrames.size();
        sendSpatial(3, second); coordinator->frame(.01f);
        require(presentation.inventories == 1 && input.clearCalls == 1);
        unsigned resyncs = 0;
        for (size_t i = sent; i < wire->sentFrames.size(); ++i)
            if (std::get<DecodedFrame>(decodeProtocolFrame(wire->sentFrames[i])).messageKind()
                == MessageKind::SessionResyncRequest) ++resyncs;
        require(resyncs == 1);
        sendSpatial(4, second, 3); sendInventory(4, second); coordinator->frame(.01f);
        require(presentation.inventories == 2 && presentation.lastGroundCell == second && input.clearCalls == 1);
        coordinator->frame(.01f);
        require(status.last != ConnectionStatus::TransportFailed);
        std::cout << "PASS travel-discontinuity-resync: newer spatial revision recovers destination baseline\n";
        return;
    }
    // Spatial correction wins the race. The previous cell's complete inventory
    // must not be reinstalled while the destination baseline is still in flight.
    sendSpatial(2, second); coordinator->frame(.01f);
    require(presentation.inventories == 1 && presentation.lastAllowLocalCellCorrection && input.clearCalls == 1);
    const auto sent = wire->sentFrames.size();
    input.nextTransition = CellTransitionCapture{ProviderResult::Accepted, CellTransition(second)};
    sendInventory(2, second); coordinator->frame(.01f);
    require(presentation.inventories == 2 && presentation.lastGroundCell == second);
    for (size_t i = sent; i < wire->sentFrames.size(); ++i)
    {
        const auto decoded = std::get<DecodedFrame>(decodeProtocolFrame(wire->sentFrames[i]));
        if (decoded.messageKind() != MessageKind::ReliableOperation) continue;
        const auto command = std::get<ReliableOperation>(decodeReliableOperation(decoded.payload()));
        require(!std::holds_alternative<CellTransition>(command.body()));
    }
    // Reverse order on return: the baseline cannot install before its committed
    // spatial snapshot. Once both arrive the old activators are replaced.
    sendInventory(3, first); coordinator->frame(.01f);
    require(presentation.inventories == 2);
    sendSpatial(3, first); coordinator->frame(.01f);
    require(presentation.inventories == 3 && presentation.lastGroundCell == first && input.clearCalls == 2
        && coordinator->multiplayerState() == MultiplayerState::Ready);
    std::cout << "PASS teleport-presentation: delayed baselines and correction echo\n";
}

void chargenInstallation()
{
    using namespace TES3MP;
    using namespace TES3MP::OpenMWAdapter;

    // Each player's completion can commit before or after its peer's. All
    // retained images must install even when movement has advanced far ahead.
    for (const uint64_t completion : {2u, 3u}) for (const unsigned order : {0u, 1u, 2u})
    {
        Input input; Presentation presentation; Status status; DisconnectOnce control;
        control.pending = false;
        auto transport = std::make_unique<IdleTransport>();
        auto* wire = transport.get(); wire->acceptConnections = true;
        auto clock = std::make_unique<Clock>(); auto* timer = clock.get();
        const auto endpoint = *ConnectionEndpoint::create("127.0.0.1", 25560);
        const auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
        const auto outbound = *OutboundQueuePolicy::create(64, 512 * 1024, 8, 4, 8, 1, 4, 1, 8, 250);
        const ReconnectConfiguration reconnect{endpoint, timeouts, outbound, testContentManifestId()};
        auto runtime = std::get<std::unique_ptr<ClientSessionRuntime>>(
            ClientSessionRuntime::create(*wire, *timer, timeouts, SessionGeneration::initial(), outbound));
        std::vector capabilities{inventoryReplicationCapability(), combatReplicationCapability(), playerAppearanceCapability(),
            personalDialogueCapability()};
        std::ranges::sort(capabilities);
        auto offer = std::get<CapabilityOffer>(CapabilityOffer::create(
            std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1,3,3)), capabilities, {}));
        const std::array password{std::byte{1}};
        require(runtime->start(endpoint, ClientHello::fromOffer(std::move(offer)),
            AuthenticationRequest::join(*AuthenticationMaterial::create(password))) == HeadlessClientResult::Accepted);
        auto coordinator = makeCoordinator(std::move(transport), std::move(clock), std::move(runtime),
            reconnect, input, presentation, status, &control);
        auto generation = SessionGeneration::initial();
        const auto hello = [&] {
            coordinator->frame(.01f);
            wire->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
                encodeServerHello(serverHello(false,false,false,true,true,3,false,false,false,false,false,true,false,false,true)),
                TransportChannel::ReliableOrdered);
            coordinator->frame(.01f);
        };
        const auto spatial = [&](uint64_t revision, uint64_t baseline) {
            if (revision == baseline)
                wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
                    encodeReliableInterestBaseline(selfBaseline(generation, false, baseline, revision)), TransportChannel::ReliableOrdered);
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
                encodeLatestWinsSnapshot(selfSnapshot(generation, false, revision, revision)), TransportChannel::LatestWins);
        };
        const auto profile = [&](uint64_t revision) {
            wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableCharacterProfile,
                encodeReliableCharacterProfile({value<SessionId>(1), generation, value<PlayerId>(1),
                    CharacterConfirmationResult::Confirmed, establishedCharacterProfile(), value<CanonicalRevision>(revision)}),
                TransportChannel::ReliableOrdered);
        };
        const auto inventory = [&](uint64_t revision) {
            auto player = playerInventoryBaseline(generation, revision, revision);
            player.stacks.clear(); player.equipment.clear();
            wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePlayerInventoryBaseline,
                encodeReliablePlayerInventoryBaseline(player), TransportChannel::ReliableOrdered);
            wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableGroundItemBaseline,
                encodeReliableGroundItemBaseline(groundItemBaseline(generation, revision, revision)), TransportChannel::ReliableOrdered);
        };
        const auto equipment = [&](uint64_t revision) {
            auto gear = equipmentSnapshot(generation, revision, revision);
            gear.characterBodies = true;
            gear.appearances = {{value<PlayerId>(1), *establishedCharacterProfile().appearance()}};
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsEquipmentSnapshot,
                encodeLatestWinsEquipmentSnapshot(gear), TransportChannel::LatestWins);
        };
        const auto combat = [&](uint64_t revision) {
            std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
            for (size_t i = 0; i < skills.size(); ++i) skills[i].skill = static_cast<ReplicatedCombatSkill>(i);
            const auto state = std::get<LatestWinsCombatSnapshot>(LatestWinsCombatSnapshot::create(
                value<SessionId>(1), generation, value<ServerTick>(revision), value<CanonicalRevision>(revision),
                value<PlayerId>(1), value<CombatRevision>(revision), 100,100,100,100,100,100,false,{},skills));
            wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsCombatSnapshot,
                encodeLatestWinsCombatSnapshot(state), TransportChannel::LatestWins);
        };
        hello();
        wire->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
            encodeAuthenticationAccepted(accepted(std::byte{7}, MinimumResumeTokenLifetimeMilliseconds, false,
                CharacterLifecycle::NewCharacter)), TransportChannel::ReliableOrdered);
        spatial(1,1); coordinator->frame(.01f);
        ReliablePersonalDialogue early{value<SessionId>(1), generation, value<ServerTick>(1), value<CanonicalRevision>(1)};
        early.story = 71; early.topics = {"early topic"}; early.revision = 1; early.command = 8;
        early.speaker = 41; early.life = 3; early.topic = "early topic";
        early.choices = {{"Retained choice", 7}}; early.response = "Missed response";
        early.messages = {"Missed message"};
        early.quests = {{"quest", 10, false}};
        early.entries = {{"quest", "info", "Frozen journal", 42, 0, 1}};
        wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePersonalDialogue,
            encodeReliablePersonalDialogue(early), TransportChannel::ReliableOrdered);
        coordinator->frame(.01f);
        require(presentation.personal.empty() && coordinator->personalDialogue().size() == 1);
        require(coordinator->submitCharacterCreation(CompleteCharacterCreation{}));
        if (order == 1) { inventory(completion); equipment(completion); }
        if (order != 2) profile(completion);
        spatial(20,1); coordinator->frame(.01f);
        require(input.calls == 0 && presentation.inventories == 0 && presentation.localItems == 2
            && control.characterControlCalls > 0);
        require(coordinator->characterLifecycle() == (order == 2
            ? CharacterLifecycle::NewCharacter : CharacterLifecycle::CreatingCharacter));
        if (order == 2) profile(completion);
        if (order != 1) inventory(completion);
        coordinator->frame(.01f);
        require(input.calls == 0 && presentation.inventories == 0);
        require(coordinator->characterLifecycle() == CharacterLifecycle::CreatingCharacter);
        equipment(completion); coordinator->frame(.01f);
        require(input.calls == 0 && presentation.inventories == 0);
        combat(completion); coordinator->frame(.01f);
        require(presentation.profiles == 1 && presentation.inventories >= 1 && presentation.localItems == 0
            && presentation.installedProfile == establishedCharacterProfile() && input.calls > 0
            && presentation.installationOrder.size() >= 3 && presentation.installationOrder[0] == 1
            && presentation.installationOrder[1] == 2 && presentation.installationOrder[2] == 3);
        require(coordinator->characterLifecycle() == CharacterLifecycle::EstablishedCharacter);

        require(presentation.personal.size() == 1 && presentation.personal.front().response.empty()
            && presentation.personal.front().messages.empty() && presentation.personal.front().choices == early.choices
            && presentation.personal.front().entries == early.entries);

        // Resume uses a new session generation and a coherent current image.
        control.pending = true; coordinator->frame(.01f);
        require(coordinator->multiplayerState() == MultiplayerState::Connecting);
        generation = *generation.next(); hello();
        wire->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
            encodeAuthenticationAccepted(accepted(std::byte{8})), TransportChannel::ReliableOrdered);
        spatial(30,30); profile(30); equipment(30); combat(30); coordinator->frame(.01f);
        const auto inputs = input.calls, installs = presentation.profiles;
        require(installs == 1);
        // Delayed private baseline recovers without duplicate resync requests.
        timer->nanoseconds = 1'100'000'000; coordinator->frame(.01f);
        unsigned resyncs = 0;
        for (const auto& sent : wire->sentFrames)
            if (std::get<DecodedFrame>(decodeProtocolFrame(sent)).messageKind() == MessageKind::SessionResyncRequest) ++resyncs;
        require(resyncs == 1 && input.calls == inputs);
        coordinator->frame(.01f);
        spatial(31,31); inventory(30); equipment(31); combat(31); coordinator->frame(.01f);
        require(presentation.profiles == 1 && input.calls == inputs);
        inventory(31); coordinator->frame(.01f);
        require(presentation.profiles == 2 && presentation.localItems == 0 && input.calls > inputs
            && coordinator->multiplayerState() == MultiplayerState::Ready);
    }
    std::cout << "PASS chargen-installation: both commit orders; reordered/delayed lanes; empty inventory; coherent profile/resources; resume and resync\n";
}

void remoteLocomotionCoordinates()
{
    using namespace TES3MP;
    using namespace TES3MP::OpenMWAdapter;
    for (double pitch : {-.5, -.1, .1, .5})
        require(std::abs(openMWRadiansFromNetwork(networkTurnFromOpenMW(pitch)) - pitch) < 1e-8);
    const auto cell = CellId::interior(value<CellSpaceId>(7));
    const auto zero = Turn32::fromValue(0);
    constexpr std::array walk{RemoteLocomotionAnimation::WalkForward, RemoteLocomotionAnimation::WalkBack,
        RemoteLocomotionAnimation::WalkLeft, RemoteLocomotionAnimation::WalkRight};
    constexpr std::array run{RemoteLocomotionAnimation::RunForward, RemoteLocomotionAnimation::RunBack,
        RemoteLocomotionAnimation::RunLeft, RemoteLocomotionAnimation::RunRight};
    constexpr std::array sneak{RemoteLocomotionAnimation::SneakForward, RemoteLocomotionAnimation::SneakBack,
        RemoteLocomotionAnimation::SneakLeft, RemoteLocomotionAnimation::SneakRight};
    const std::array directions{std::pair{0.,1.}, std::pair{0.,-1.}, std::pair{-1.,0.}, std::pair{1.,0.},
        std::pair{-1.,1.}, std::pair{1.,1.}, std::pair{-1.,-1.}, std::pair{1.,-1.}};
    for (int heading = -4; heading <= 12; ++heading)
        for (const auto mode : {LocomotionMode::Walk, LocomotionMode::Run, LocomotionMode::Sneak})
            for (size_t direction = 0; direction < directions.size(); ++direction)
            {
                const double yaw = heading * std::numbers::pi / 4;
                const auto [right, forward] = directions[direction];
                const auto intent = mapPlanarMovement(right, forward, yaw, mode);
                const auto velocity = intent.desiredVelocity();
                require(intent.rootFacing() == networkTurnFromOpenMW(yaw));
                const auto orientation = Orientation3(zero, zero, intent.rootFacing());
                const auto position = Position3(100 * 1024, 200 * 1024, 300 * 1024);
                const auto tick = value<ServerTick>(100);
                const SpatialEntitySnapshot player(tick, value<PlayerId>(1), value<EntityId>(2), value<AppearanceId>(1),
                    EntityRevision::initial(), AuthorityEpoch::initial(), Transform(cell, position, orientation), velocity, mode);
                const ActorSpatialSnapshot npc(tick, value<ActorId>(1), value<EntityId>(9), value<ActorPrototypeId>(1),
                    EntityRevision::initial(), AuthorityEpoch::initial(), Transform(cell, position, orientation), velocity, ActorActivity::Wander);
                NullRemoteMotionMetricSink metrics;
                RemoteMotionBuffer playerMotion(metrics), npcMotion(metrics), nativeMotion(metrics);
                const auto now = MonotonicInstant::fromNanoseconds(0);
                require(playerMotion.observe(player, now) && npcMotion.observe(npc, now));
                NativeActorMotion native;
                native.placement = 9; native.tick = 100; native.yaw = float(yaw);
                native.position = {100,200,300};
                native.velocity = {float(double(velocity.x()) * 30 / 1024), float(double(velocity.y()) * 30 / 1024),0};
                require(nativeMotion.observe(native, cell, now));
                const auto playerPose = *playerMotion.advance(now), npcPose = *npcMotion.advance(now);
                auto nativePose = *nativeMotion.advance(now);
                // Native motion carries no gait; direction is shared for every gait.
                nativePose.locomotionMode = mode;
                auto actorPose = npcPose; actorPose.locomotionMode = mode;
                const auto& expected = mode == LocomotionMode::Run ? run : mode == LocomotionMode::Sneak ? sneak : walk;
                const auto matches = [&](RemoteLocomotionAnimation animation) {
                    if (direction < 4) return animation == expected[direction];
                    return animation == expected[forward > 0 ? 0 : 1] || animation == expected[right < 0 ? 2 : 3];
                };
                require(matches(remoteLocomotionAnimation(playerPose)) && matches(remoteLocomotionAnimation(actorPose))
                    && matches(remoteLocomotionAnimation(nativePose)));
                require(playerPose.x == position.x() && playerPose.y == position.y() && playerPose.z == position.z()
                    && nativePose.velocity == velocity && nativePose.x == position.x() && nativePose.y == position.y());
                require(std::abs(std::sin(openMWRadiansFromNetwork(orientation.z())) - std::sin(yaw)) < 1e-8
                    && std::abs(std::cos(openMWRadiansFromNetwork(orientation.z())) - std::cos(yaw)) < 1e-8);
                const auto later = MonotonicInstant::fromNanoseconds(100'000'000);
                const auto moved = Position3(position.x() + 3 * velocity.x(), position.y() + 3 * velocity.y(), position.z());
                const SpatialEntitySnapshot next(value<ServerTick>(103), player.playerId(), player.entityId(), player.appearanceId(),
                    value<EntityRevision>(2), player.authorityEpoch(), Transform(cell, moved, orientation), velocity, mode);
                require(playerMotion.observe(next, later));
                // Let the existing correction blend finish before measuring
                // the world-space midpoint between the retained samples.
                const auto interpolated = *playerMotion.advance(MonotonicInstant::fromNanoseconds(200'000'000), 101.5);
                require(std::abs(interpolated.x - (position.x() + 1.5 * velocity.x())) < .01
                    && std::abs(interpolated.y - (position.y() + 1.5 * velocity.y())) < .01
                    && interpolated.z == position.z());
            }
    std::cout << "PASS remote-locomotion-coordinates: players and both NPC streams; forward/back/strafe/diagonals; 17 headings; walk/run/sneak; world interpolation unchanged\n";
}

int main(int argc, char** argv)
{
    using namespace TES3MP;
    using namespace TES3MP::OpenMWAdapter;
    if (argc == 2 && std::string_view(argv[1]) == "snapshot-publications")
    {
        teleportPresentation(false, false, false, false, false, false, 0, 0, true);
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "personal-dialogue")
    {
        using namespace TES3MP;
        ClientDialogueIntent command{ value<SessionId>(1), SessionGeneration::initial(), value<CommandSequence>(2),
            value<CommandId>(3), value<CanonicalRevision>(4), { 71, 41, 3, 0, "arbitrary topic", -1 } };
        const auto bytes = encodeClientDialogueIntent(command);
        require(decodeClientDialogueIntent(bytes) == command);
        for (size_t n = 0; n < bytes.size(); ++n)
            require(!decodeClientDialogueIntent(std::span(bytes).first(n)));
        auto malformed = bytes;
        malformed.push_back(std::byte{ 0 });
        require(!decodeClientDialogueIntent(malformed));
        std::fill(malformed.begin() + 41, malformed.begin() + 49, std::byte{ 0 });
        require(!decodeClientDialogueIntent(malformed));
        command.intent.topic = std::string(129, 'x');
        require(encodeClientDialogueIntent(command).empty());
        ReliablePersonalDialogue view{ value<SessionId>(1), SessionGeneration::initial(), value<ServerTick>(1),
            value<CanonicalRevision>(1) };
        view.story = 71;
        view.revision = 1;
        view.command = 3;
        view.speaker = 41;
        view.life = 3;
        view.topic = "arbitrary topic";
        view.response = "Committed response";
        view.choices = { { "Proceed", 7 } };
        view.quests = { { "quest", -2, false } };
        view.entries = { { "quest", "info", "Committed for Ada ^PCName", 42, 0, 1 } };
        view.topics = { "topic" };
        view.messages = { "Private message" };
        const auto encoded = encodeReliablePersonalDialogue(view);
        require(decodeReliablePersonalDialogue(encoded) == view);
        for (size_t n = 0; n < encoded.size(); ++n)
            require(!decodeReliablePersonalDialogue(std::span(encoded).first(n)));
        malformed = encoded;
        malformed.push_back(std::byte{ 0 });
        require(!decodeReliablePersonalDialogue(malformed));
        malformed = encoded; malformed[0] = std::byte{1};
        require(!decodeReliablePersonalDialogue(malformed));
        auto badJournal = view; badJournal.entries.front().dayOfMonth = 0;
        require(encodeReliablePersonalDialogue(badJournal).empty());
        badJournal = view; badJournal.entries.front().text.assign(4097, 'x');
        require(encodeReliablePersonalDialogue(badJournal).empty());
        badJournal = view; auto sameIdentity = badJournal.entries.front(); sameIdentity.text = "Changed";
        badJournal.entries.push_back(sameIdentity);
        require(encodeReliablePersonalDialogue(badJournal).empty());
        view.choices.push_back({ "duplicate", 7 });
        require(encodeReliablePersonalDialogue(view).empty());
        view.choices.resize(1);
        view.response = std::string(4097, 'x');
        require(encodeReliablePersonalDialogue(view).empty());
        view.response = "Committed response";
        view.encounter = DialogueEncounterStatus{ 41, 1, 2, 3, 4, "fargoth", 901, 4, 11, 2, 2, true, true };
        const auto encodedV4 = encodeReliablePersonalDialogue(view);
        require(!encodedV4.empty() && encodedV4[0] == std::byte{ 4 }
            && decodeReliablePersonalDialogue(encodedV4) == view);
        for (size_t n = 0; n < encodedV4.size(); ++n)
            require(!decodeReliablePersonalDialogue(std::span(encodedV4).first(n)));
        auto badParty = view;
        badParty.encounter->partyRevision = 0;
        require(encodeReliablePersonalDialogue(badParty).empty());
        badParty = view;
        badParty.encounter->physicalScope = 0;
        require(encodeReliablePersonalDialogue(badParty).empty());
        // Wire version 5 carries Goodbye; >16 topics/quests (up to 64) round-trip cleanly.
        {
            auto v5 = view;
            v5.choices.clear();
            v5.goodbye = true;
            v5.topics.clear();
            v5.quests.clear();
            for (int i = 0; i < 24; ++i)
            {
                v5.topics.push_back("topic_" + std::to_string(i));
                v5.quests.push_back({ "quest_" + std::to_string(i), i * 10, i % 2 == 0 });
            }
            v5.entries.clear();
            const auto encodedV5 = encodeReliablePersonalDialogue(v5);
            require(!encodedV5.empty() && encodedV5[0] == std::byte{ 5 }
                && decodeReliablePersonalDialogue(encodedV5) == v5);
            for (size_t n = 0; n < encodedV5.size(); ++n)
                require(!decodeReliablePersonalDialogue(std::span(encodedV5).first(n)));
            auto trailingV5 = encodedV5;
            trailingV5.push_back(std::byte{ 0 });
            require(!decodeReliablePersonalDialogue(trailingV5));
            auto badGoodbyeChoice = view;
            badGoodbyeChoice.goodbye = true;
            require(encodeReliablePersonalDialogue(badGoodbyeChoice).empty()); // Goodbye forbids pending choices.
            auto badGoodbyeRev = v5;
            badGoodbyeRev.revision = 0;
            badGoodbyeRev.command = 0;
            badGoodbyeRev.speaker = 0;
            badGoodbyeRev.life = 0;
            badGoodbyeRev.topic.clear();
            badGoodbyeRev.response.clear();
            badGoodbyeRev.messages.clear();
            require(encodeReliablePersonalDialogue(badGoodbyeRev).empty()); // Goodbye forbids revision 0.
            auto tooManyTopics = v5;
            while (tooManyTopics.topics.size() <= 64)
                tooManyTopics.topics.push_back("extra_" + std::to_string(tooManyTopics.topics.size()));
            require(encodeReliablePersonalDialogue(tooManyTopics).empty()); // 65 topics exceeds 64 bound.
        }
        // Wire version 6 carries authoritative per-speaker topics (including empty 0-topic lists) without breaking v2..v5.
        {
            auto v6 = view;
            v6.speakerTopics = std::vector<DialogueAvailableTopic>{
                { "ring", 10001, 1 },
                { "Seyda Neen", StockDialogueStory, 0 },
            };
            const auto encodedV6 = encodeReliablePersonalDialogue(v6);
            require(!encodedV6.empty() && encodedV6[0] == std::byte{ 6 }
                && decodeReliablePersonalDialogue(encodedV6) == v6);
            for (size_t n = 0; n < encodedV6.size(); ++n)
                require(!decodeReliablePersonalDialogue(std::span(encodedV6).first(n)));
            auto trailingV6 = encodedV6;
            trailingV6.push_back(std::byte{ 0 });
            require(!decodeReliablePersonalDialogue(trailingV6));
            // Empty speakerTopics vector must still encode as v6 so client distinguishes 0-topic NPCs from absent snapshot.
            auto emptyV6 = view;
            emptyV6.speakerTopics = std::vector<DialogueAvailableTopic>{};
            const auto encodedEmpty = encodeReliablePersonalDialogue(emptyV6);
            require(!encodedEmpty.empty() && encodedEmpty[0] == std::byte{ 6 }
                && decodeReliablePersonalDialogue(encodedEmpty) == emptyV6);
            // Reject duplicate case-insensitive topic names, zero story, out-of-range flags, revision 0, and >128 bound.
            auto dupCase = v6;
            dupCase.speakerTopics->push_back({ "RING", 10002, 0 });
            require(encodeReliablePersonalDialogue(dupCase).empty());
            auto zeroStory = v6;
            zeroStory.speakerTopics->push_back({ "bad", 0, 0 });
            require(encodeReliablePersonalDialogue(zeroStory).empty());
            auto badFlags = v6;
            badFlags.speakerTopics->push_back({ "bad", 10001, 4 });
            require(encodeReliablePersonalDialogue(badFlags).empty());
            auto revZero = v6;
            revZero.revision = 0;
            revZero.command = 0;
            revZero.speaker = 0;
            revZero.life = 0;
            revZero.topic.clear();
            revZero.response.clear();
            revZero.choices.clear();
            revZero.messages.clear();
            require(encodeReliablePersonalDialogue(revZero).empty());
            auto tooManySpeakerTopics = v6;
            tooManySpeakerTopics.speakerTopics->clear();
            for (size_t i = 0; i <= MaximumSpeakerTopics; ++i)
                tooManySpeakerTopics.speakerTopics->push_back({ "spk_" + std::to_string(i), 10001, 0 });
            require(encodeReliablePersonalDialogue(tooManySpeakerTopics).empty());
        }
        // ClientPartyCommand codec bounds and all 5 party command kinds.
        const std::array<PartyIntent, 6> validPartyIntents{{
            { 71, 501, 1, 1, PartyCommandKind::Enroll, false },
            { 71, 501, 1, 2, PartyCommandKind::Enroll, true },
            { 71, 0, 0, 2, PartyCommandKind::Leave, false },
            { 71, 0, 0, 0, PartyCommandKind::Dissolve, false },
            { 71, 0, 0, 0, PartyCommandKind::Resume, true },
            { 71, 0, 2, 0, PartyCommandKind::TransferController, false },
        }};
        for (const auto& pi : validPartyIntents)
        {
            ClientPartyCommand cmd{ value<SessionId>(1), SessionGeneration::initial(), value<CommandSequence>(2),
                value<CommandId>(3), value<CanonicalRevision>(4), pi };
            const auto pBytes = encodeClientPartyCommand(cmd);
            require(!pBytes.empty() && decodeClientPartyCommand(pBytes) == cmd);
            for (size_t n = 0; n < pBytes.size(); ++n)
                require(!decodeClientPartyCommand(std::span(pBytes).first(n)));
            auto trailing = pBytes;
            trailing.push_back(std::byte{ 0 });
            require(!decodeClientPartyCommand(trailing));
        }
        const std::array<PartyIntent, 6> invalidPartyIntents{{
            { StockDialogueStory, 501, 1, 1, PartyCommandKind::Enroll, false },
            { 71, 501, 1, 1, PartyCommandKind::Enroll, true }, // Controller cannot self-enroll as helper.
            { 71, 501, 0, 2, PartyCommandKind::Leave, false }, // Leave forbids partyId.
            { 71, 0, 0, 1, PartyCommandKind::Dissolve, false }, // Dissolve forbids targetPlayer.
            { 71, 0, 0, 0, PartyCommandKind::TransferController, false }, // Missing new controller.
            { 71, 0, 2, 0, static_cast<PartyCommandKind>(9), false }, // Unknown kind.
        }};
        for (const auto& bad : invalidPartyIntents)
        {
            ClientPartyCommand cmd{ value<SessionId>(1), SessionGeneration::initial(), value<CommandSequence>(2),
                value<CommandId>(3), value<CanonicalRevision>(4), bad };
            require(encodeClientPartyCommand(cmd).empty());
        }
        for (int scenario = 1; scenario <= 5; ++scenario)
            teleportPresentation(false, false, false, false, false, false, 0, scenario);
        std::cout << "PASS personal dialogue: bounded decode; capability/session/generation; scoped committed "
                     "presentation; duplicate/stale/conflict suppression; silent installed state; owned pending "
                     "receipt/rejection retry and intent wire\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "ambient")
    {
        ReliableAmbientBatch batch{value<SessionId>(1), SessionGeneration::initial(), value<ServerTick>(2),
            value<CanonicalRevision>(2), 40, std::string(128, 's'), std::vector<std::string>(8, std::string(256, 'm'))};
        const auto bytes = encodeReliableAmbientBatch(batch);
        require(!bytes.empty() && decodeReliableAmbientBatch(bytes) == batch);
        for (size_t size = 0; size < bytes.size(); ++size) require(!decodeReliableAmbientBatch(std::span(bytes).first(size)));
        auto bad = bytes; bad.push_back(std::byte{0}); require(!decodeReliableAmbientBatch(bad));
        bad = bytes; bad[0] = std::byte{2}; require(!decodeReliableAmbientBatch(bad));
        bad = bytes; std::fill(bad.begin() + 1, bad.begin() + 9, std::byte{0}); require(!decodeReliableAmbientBatch(bad));
        bad = bytes; bad[41] = bad[42] = std::byte{255}; require(!decodeReliableAmbientBatch(bad));
        bad = bytes; bad[43 + 128] = std::byte{9}; require(!decodeReliableAmbientBatch(bad));
        batch.messages.emplace_back("excess"); require(encodeReliableAmbientBatch(batch).empty());
        batch.messages.resize(1); batch.messages[0].push_back('m'); require(encodeReliableAmbientBatch(batch).empty());
        batch.messages = {std::string("a\0b", 3)}; require(encodeReliableAmbientBatch(batch).empty());
        const auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 10, 10));
        const std::array required{ambientPresentationCapability()};
        const auto server = std::get<CapabilityOffer>(CapabilityOffer::create(versions, {}, required, testContentManifestId()));
        require(std::holds_alternative<ServerHello>(negotiateClientHello(makeClientHello(testContentManifestId()), server)));
        const auto legacy = std::get<CapabilityOffer>(CapabilityOffer::create(versions, {}, {}, testContentManifestId()));
        require(!std::holds_alternative<ServerHello>(negotiateClientHello(ClientHello::fromOffer(legacy), server)));
        for (int scenario : {1, 2, 3, 4}) teleportPresentation(false, false, false, false, false, false, scenario);
        std::cout << "PASS ambient: bounded atomic decode, capability/session/generation, duplicate/stale/conflict rejection, presentation and reentry\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "player-physics")
    {
        const auto now = [](uint64_t ns) { return MonotonicInstant::fromNanoseconds(ns); };
        const auto zero = Turn32::fromValue(0);
        const LocomotionIntent held(LocomotionMode::Run, zero, LinearVelocity3(0, 0, 0), {}, {},
            PlayerMovementControls{1024, 0, 0, zero, false});
        const LocomotionIntent stopped(LocomotionMode::Walk, zero, LinearVelocity3(0, 0, 0), {}, {}, PlayerMovementControls{});
        MotionIntentTracker tracker;
        // Fractional frame timing must not accumulate into a lost control tick
        // every other send. Late frames skip missed slots without a burst.
        MotionIntentTracker cadence;
        uint64_t sends = 0;
        for (uint64_t frame = 0; frame <= 120; ++frame)
        {
            const auto instant = now(frame * 16'666'666);
            cadence.sample(held, instant);
            if (const auto next = cadence.next({0, 0, 0}))
                require(cadence.markQueued(value<CommandSequence>(++sends), *next, instant));
        }
        require(sends == 60);
        cadence.sample(stopped, now(4'000'000'000));
        require(cadence.next({0, 0, 0}) == stopped);
        require(cadence.markQueued(value<CommandSequence>(++sends), stopped, now(4'000'000'000)));
        require(!cadence.next({0, 0, 0}));
        tracker.sample(held, now(0));
        require(tracker.next({0, 0, 0}) == held);
        require(tracker.markQueued(value<CommandSequence>(1), held, now(0)));
        require(tracker.latestControlSubsteps(value<LocomotionInputSequence>(1), now(0)) == 0);
        require(tracker.latestControlSubsteps(value<LocomotionInputSequence>(1), now(16'666'667)) == 1);
        require(tracker.latestControlSubsteps(value<LocomotionInputSequence>(1), now(33'333'334)) == 2);
        require(tracker.latestControlSubsteps(value<LocomotionInputSequence>(1), now(50'000'000)) == 2);
        require(tracker.latestControlSubsteps(value<LocomotionInputSequence>(99), now(0)) == 2);
        tracker.sample(stopped, now(10'000'000));
        require(!tracker.next({0, 0, 0})); // Multiple render samples cannot buy replay time.
        tracker.sample(held, now(33'333'334));
        require(tracker.next({0, 0, 0}) == held); // Heartbeat proceeds while acknowledgements are delayed.
        require(tracker.markQueued(value<CommandSequence>(2), held, now(33'333'334)));
        tracker.sample(stopped, now(66'666'668));
        require(tracker.next({0, 0, 0}) == stopped);
        ClientLocomotionHistory history;
        require(history.retain(value<CommandSequence>(1), PlayerLocomotionInput(
            value<LocomotionInputTick>(1), value<LocomotionInputSequence>(1), held)));
        require(history.retain(value<CommandSequence>(2), PlayerLocomotionInput(
            value<LocomotionInputTick>(2), value<LocomotionInputSequence>(2), stopped)));
        PlayerPhysicsBaseline physics;
        physics.inertia = {1, 2, 3}; physics.grounded = true; physics.consumedCommand = 1;
        const auto baseline = remoteSample(4, 4, 1024);
        const auto replay = history.reconcile(baseline, value<CommandSequence>(1), false, physics);
        require(replay.root == baseline.transform() && replay.physics == physics
            && replay.physicsReplay.size() == 1 && replay.physicsReplay.front().intent() == stopped);
        const auto reset = history.reconcile(remoteSample(5, 5, 4096, 0, 2), std::nullopt, false, physics);
        require(reset.hardDiscontinuity && reset.physicsReplay.empty() && history.size() == 0);
        tracker.clear(); tracker.sample(stopped, now(66'666'668));
        require(tracker.next({0, 0, 0}) == stopped);
        require(tracker.markQueued(value<CommandSequence>(3), stopped, now(66'666'668)));
        const LocomotionIntent jump(LocomotionMode::Walk, zero, LinearVelocity3(0,0,0), {}, {},
            PlayerMovementControls{0, 0, 0, zero, true});
        tracker.sample(jump, now(70'000'000));
        tracker.sample(stopped, now(100'000'002));
        const auto pulse = tracker.next({0,0,0});
        require(pulse && pulse->controls()->jump); // A short press survives the send cadence.
        require(tracker.markQueued(value<CommandSequence>(4), *pulse, now(100'000'002)));
        tracker.sample(stopped, now(133'333'336));
        require(tracker.next({0,0,0})->controls()->jump); // Loss repeats the edge until the solver acknowledges it.
        tracker.observeAcknowledgement(value<CommandSequence>(4), now(140'000'000));
        require(tracker.next({0,0,0}) == stopped);
        std::cout << "PASS player-physics controls and replay history\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "remote-locomotion-coordinates")
    {
        remoteLocomotionCoordinates(); return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "chargen-installation")
    {
        chargenInstallation(); return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "projectile-presentation")
    {
        ActorPresentationTimeline timeline;
        PhysicalProjectileSnapshot shot{1, 0, 1, 1, 9, 100, "iron arrow", {0, 0, 110}, {0, 900, 0}};
        MagicProjectileSnapshot magicShot{1, 0, 1, 1, 19, "fireball", {0, 0, 110}, {0, 900, 0}};
        bool magicActive = true;
        std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
        for (size_t i = 0; i < skills.size(); ++i) skills[i].skill = ReplicatedCombatSkill(i);
        const auto observe = [&](uint64_t tick, uint64_t generation = 1) {
            const std::array flights{shot};
            const std::vector<MagicProjectileSnapshot> magicFlights = magicActive
                ? std::vector<MagicProjectileSnapshot>{magicShot} : std::vector<MagicProjectileSnapshot>{};
            const auto created = LatestWinsCombatSnapshot::create(*SessionId::fromValue(1),
                *SessionGeneration::fromValue(generation), *ServerTick::fromValue(tick),
                *CanonicalRevision::fromValue(tick), *PlayerId::fromValue(1), CombatRevision::initial(),
                100, 100, 100, 100, 100, 100, false, {}, skills, {}, {}, {}, {}, {}, flights, magicFlights);
            require(std::holds_alternative<LatestWinsCombatSnapshot>(created));
            const auto& original = std::get<LatestWinsCombatSnapshot>(created);
            timeline.observe(std::get<LatestWinsCombatSnapshot>(
                decodeLatestWinsCombatSnapshot(encodeLatestWinsCombatSnapshot(original))));
        };
        const auto now = [](uint64_t ns) { return MonotonicInstant::fromNanoseconds(ns); };
        observe(100); timeline.advance(now(0));
        shot.position[1] = 120; magicShot.position[1] = 120; observe(104);
        timeline.advance(now(50'000'000));
        require(timeline.sampleProjectiles().size() == 1
            && std::abs(timeline.sampleProjectiles()[0].position[1] - 45.f) < .001f
            && timeline.sampleMagicProjectiles().size() == 1
            && std::abs(timeline.sampleMagicProjectiles()[0].position[1] - 45.f) < .001f);
        timeline.advance(now(1'000'000'000));
        require(timeline.sampleProjectiles()[0].position[1] == 120.f); // Loss holds the committed endpoint.
        require(timeline.sampleMagicProjectiles()[0].position[1] == 120.f);
        shot.terminal = 1; shot.position[1] = 150; magicActive = false; observe(108);
        timeline.advance(now(2'000'000'000));
        require(timeline.sampleProjectiles().empty()); // Contact removes the model.
        require(timeline.sampleMagicProjectiles().empty());
        require(timeline.sampleTerminalCues().size() == 1
            && timeline.sampleTerminalCues()[0].position[1] == 150.f);
        observe(120, 2);
        require(timeline.sampleProjectiles().empty()); // Reconnect restores the terminal receipt without replay.
        require(timeline.sampleMagicProjectiles().empty());
        timeline.advance(now(2'000'000'000));
        require(timeline.sampleTerminalCues().empty());
        shot = {1, 1, 1, 1, 11, 122, "iron arrow", {0, 15, 110}, {0, 0, 0}};
        observe(125, 2); timeline.advance(now(2'100'000'000));
        require(timeline.sampleTerminalCues().size() == 1
            && timeline.sampleTerminalCues()[0].command == 11); // No flight snapshot arrived.
        timeline.advance(now(2'400'000'000));
        require(timeline.sampleTerminalCues().empty());
        shot = {1, 0, 1, 1, 10, 124, "iron arrow", {0, 0, 110}, {0, 900, 0}};
        magicShot.command = 20; magicActive = true;
        observe(126, 2); timeline.advance(now(3'000'000'000));
        require(timeline.sampleProjectiles().size() == 1 && timeline.sampleProjectiles()[0].command == 10
            && timeline.sampleMagicProjectiles().size() == 1
            && timeline.sampleMagicProjectiles()[0].command == 20);
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "combat-audit")
    {
        // 1. Empty combat snapshot after active projectiles/poses clears stale state instead of freezing forever,
        //    and clear() resets terminal-cue dedup while reconnect preserves it.
        ActorPresentationTimeline timeline;
        std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
        for (size_t i = 0; i < skills.size(); ++i) skills[i].skill = ReplicatedCombatSkill(i);
        const auto sendSnapshot = [&](uint64_t tick, uint64_t gen,
            std::span<const ActorPresentationSnapshot> poses,
            std::span<const PhysicalProjectileSnapshot> arrows,
            std::span<const MagicProjectileSnapshot> bolts) {
            std::vector<ActorCombatSnapshot> actors;
            for (const auto& p : poses)
                if (p.kind == 2) actors.push_back(ActorCombatSnapshot{ *ActorId::fromValue(p.id) });
            const auto created = LatestWinsCombatSnapshot::create(*SessionId::fromValue(1),
                *SessionGeneration::fromValue(gen), *ServerTick::fromValue(tick),
                *CanonicalRevision::fromValue(tick), *PlayerId::fromValue(1), CombatRevision::initial(),
                100, 100, 100, 100, 100, 100, false, actors, skills, {}, {}, {}, {}, poses, arrows, bolts);
            require(std::holds_alternative<LatestWinsCombatSnapshot>(created));
            timeline.observe(std::get<LatestWinsCombatSnapshot>(created));
        };
        const auto now = [](uint64_t ns) { return MonotonicInstant::fromNanoseconds(ns); };
        ActorPresentationSnapshot pose;
        pose.id = 42; pose.kind = 2;
        const std::array<ActorPresentationSnapshot, 1> poses{ pose };
        const std::array<PhysicalProjectileSnapshot, 1> arrows{
            PhysicalProjectileSnapshot{1, 1, 1, 1, 55, 10, "iron arrow", {0, 10, 110}, {0, 0, 0}} };
        const std::array<MagicProjectileSnapshot, 1> bolts{
            MagicProjectileSnapshot{1, 0, 1, 1, 56, "fireball", {0, 10, 110}, {0, 900, 0}} };
        sendSnapshot(10, 1, poses, arrows, bolts);
        timeline.advance(now(0));
        require(timeline.sample(2, 42).has_value() && timeline.sampleMagicProjectiles().size() == 1
            && timeline.sampleTerminalCues().size() == 1);
        sendSnapshot(14, 1, {}, {}, {});
        timeline.advance(now(500'000'000));
        require(!timeline.sample(2, 42).has_value() && timeline.sampleProjectiles().empty()
            && timeline.sampleMagicProjectiles().empty());
        // Full disconnect clear() resets terminal-cue history so a new session can play the cue again.
        timeline.clear();
        sendSnapshot(10, 1, {}, arrows, {});
        timeline.advance(now(600'000'000));
        require(timeline.sampleTerminalCues().size() == 1);

        // 2. Outbound queue backpressure (QueueRejected) on melee/magic must not close transport.
        const auto endpoint = *ConnectionEndpoint::create("127.0.0.1", 25565);
        const auto timeouts = *SessionTimeoutPolicy::create(10'000'000'000, 10'000'000'000, 10'000'000'000);
        // Limit reliable rate burst to 1 per 1000 ms so a second command on the same frame gets QueueRejected.
        const auto tightOutbound = *OutboundQueuePolicy::create(1, 512 * 1024, 1, 1, 1, 1'000, 1, 1, 8, 250);
        const ReconnectConfiguration reconnect{ endpoint, timeouts, tightOutbound, testContentManifestId() };
        auto transport = std::make_unique<IdleTransport>();
        auto* wire = transport.get();
        wire->acceptConnections = true;
        auto clock = std::make_unique<Clock>();
        auto* timer = clock.get();
        auto runtime = std::get<std::unique_ptr<ClientSessionRuntime>>(
            ClientSessionRuntime::create(*transport, *clock, timeouts, SessionGeneration::initial(), tightOutbound));
        std::vector<CapabilityId> caps{ combatReplicationCapability(), authoritativeInstantMagicCapability(),
            authoritativeTimedAreaMagicCapability() };
        std::ranges::sort(caps);
        auto offer = std::get<CapabilityOffer>(CapabilityOffer::create(
            std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 2)), caps, {}));
        require(runtime->start(endpoint, ClientHello::fromOffer(std::move(offer)),
                    AuthenticationRequest::join(*AuthenticationMaterial::create(std::array{ std::byte{ 'o' } })))
            == HeadlessClientResult::Accepted);
        Input input; Presentation presentation; Status status;
        auto coordinator = makeCoordinator(
            std::move(transport), std::move(clock), std::move(runtime), reconnect, input, presentation, status);
        require(static_cast<bool>(coordinator));
        coordinator->frame(.01f);
        timer->nanoseconds += 2'000'000'000;
        wire->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
            encodeServerHello(serverHello(false, false, false, false, true, 2, false, false, false, false, true)),
            TransportChannel::ReliableOrdered);
        coordinator->frame(.01f);
        timer->nanoseconds += 2'000'000'000;
        const auto generation = SessionGeneration::initial();
        wire->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
            encodeAuthenticationAccepted(accepted(std::byte{ 9 })), TransportChannel::ReliableOrdered);
        wire->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
            encodeReliableInterestBaseline(selfBaseline(generation, false, 1, 1)), TransportChannel::ReliableOrdered);
        wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
            encodeLatestWinsSnapshot(selfSnapshot(generation, false, 1, 1)), TransportChannel::LatestWins);
        const auto combatInit = std::get<LatestWinsCombatSnapshot>(LatestWinsCombatSnapshot::create(
            *SessionId::fromValue(1), generation, *ServerTick::fromValue(1), *CanonicalRevision::fromValue(1),
            *PlayerId::fromValue(1), CombatRevision::initial(), 100, 100, 100, 100, 100, 100, false, {}, skills));
        wire->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsCombatSnapshot,
            encodeLatestWinsCombatSnapshot(combatInit), TransportChannel::LatestWins);
        coordinator->frame(.01f);
        require(coordinator->multiplayerState() == MultiplayerState::Ready);
        // Queue a melee attack and a magic use in the same frame into the 1-token outbound queue.
        timer->nanoseconds += 2'000'000'000;
        const auto sentBefore = wire->sentFrames.size();
        input.nextMelee = MeleeAttackCapture{ ActorId::fromValue(7), value<ServerTick>(1),
            CombatRevision::initial(), CombatRevision::initial(), MeleeAttackType::Chop, 1.f };
        input.nextMagic = MagicUseCapture{ MagicUseSourceKind::Spell, 1001, MagicUseTargetKind::Self, 0,
            value<ServerTick>(1), CombatRevision::initial(), CombatRevision::initial(), InventoryRevision::initial() };
        coordinator->frame(.01f);
        require(input.meleeCalls >= 1 && input.magicCalls >= 1 && wire->sentFrames.size() == sentBefore + 1
            && status.last != ConnectionStatus::TransportFailed
            && coordinator->multiplayerState() == MultiplayerState::Ready);

#ifdef TES3MP_ADAPTER_TEST_HAS_GNS
        // 3. ClientLauncher::resetToIdle transitions Failed -> Idle for single-player recovery.
        ClientProviders providers{ &input, &presentation, &status };
        auto launcher = makeClientLauncher({ 25565, 1'000, {},
            std::filesystem::temp_directory_path(), {}, {}, testContentManifestId(), providers });
        require(static_cast<bool>(launcher));
        require(launcher->connect("127.0.0.1:9"));
        launcher->confirmGameStart(false);
        require(launcher->multiplayerState() == MultiplayerState::Failed);
        launcher->resetToIdle();
        require(launcher->multiplayerState() == MultiplayerState::Idle);
#endif
        std::cout << "PASS combat-audit: empty presentation flush, terminal clear, QueueRejected resilience, resetToIdle\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "cast-presentation")
    {
        ActorPresentationTimeline timeline;
        ActorPresentationSnapshot pose;
        pose.id = 9; pose.kind = 2;
        ActorCombatSnapshot actor{*ActorId::fromValue(9)};
        actor.castId = 10; actor.castPhase = 3; actor.castRange = 2;
        actor.castElapsed = 8; actor.castRelease = 10; actor.castStop = 20;
        std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
        for (size_t i = 0; i < skills.size(); ++i) skills[i].skill = ReplicatedCombatSkill(i);
        auto observe = [&](uint64_t tick, uint64_t generation = 1) {
            auto player = pose;
            player.kind = 1; player.id = 1; player.cast = actor.castId;
            player.castPhase = actor.castPhase; player.castRange = actor.castRange;
            player.castElapsed = actor.castElapsed; player.castRelease = actor.castRelease; player.castStop = actor.castStop;
            const std::array presentation{player, pose};
            const auto snapshot = std::get<LatestWinsCombatSnapshot>(LatestWinsCombatSnapshot::create(
                *SessionId::fromValue(1), *SessionGeneration::fromValue(generation), *ServerTick::fromValue(tick),
                *CanonicalRevision::fromValue(tick), *PlayerId::fromValue(1), CombatRevision::initial(),
                100, 100, 100, 100, 100, 100, false, std::span(&actor, 1), skills, {}, {}, {}, {}, presentation));
            timeline.observe(std::get<LatestWinsCombatSnapshot>(decodeLatestWinsCombatSnapshot(encodeLatestWinsCombatSnapshot(snapshot))));
        };
        const auto sample = [&] {
            const auto npc = timeline.sample(2,9), player = timeline.sample(1,1);
            require(npc && player && npc->cast == player->cast && npc->castFrame == player->castFrame
                && npc->castPhase == player->castPhase && npc->life == player->life && npc->bodyState == player->bodyState);
            return npc;
        };
        const auto advance = [&](uint64_t ns) { timeline.advance(MonotonicInstant::fromNanoseconds(ns)); };
        observe(100); advance(0);
        actor.castElapsed = 12; actor.castPhase = 5; observe(104);
        advance(50'000'000);
        require(sample()->castFrame == 9.5f && sample()->castPhase == 3);
        advance(100'000'000);
        require(sample()->castFrame == 11 && sample()->castPhase == 5);
        advance(1'000'000'000);
        require(sample()->castFrame == 12); // Starvation cannot finish recovery.
        observe(108); advance(1'050'000'000);
        require(sample()->castFrame == 12); // Inactive simulation pauses.
        actor.castId = 0; actor.castPhase = actor.castRange = 0;
        actor.castElapsed = actor.castRelease = actor.castStop = 0;
        pose.bodyState = 4; pose.bodyAction = 110; pose.hitGroup = 1; pose.bodyStop = 10;
        observe(110); advance(2'000'000'000);
        require(!sample()->cast && sample()->bodyState == 4);
        pose.bodyState = 1; pose.bodyAction = 0; pose.hitGroup = 0; pose.bodyStop = 0;
        actor.castId = 111; actor.castPhase = 5; actor.castElapsed = 15;
        actor.castRelease = 10; actor.castStop = 20;
        observe(120, 2);
        require(sample()->cast == 111 && sample()->castFrame == 15);
        pose.life = 2; actor.castId = 121; actor.castPhase = 3; actor.castElapsed = 1;
        observe(124, 2); advance(3'000'000'000); advance(3'050'000'000);
        require(sample()->life == 1 && sample()->castFrame == 15);
        advance(4'000'000'000);
        require(sample()->life == 2 && sample()->castFrame == 1);
        std::cout << "PASS cast-presentation: release/recovery, loss, pause, interruption, generation and life\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "actor-presentation")
    {
        ActorPresentationTimeline timeline;
        ActorPresentationSnapshot pose;
        pose.id = pose.kind = 1; pose.action = 10; pose.phase = 1;
        pose.group = "weapononehand"; pose.rate = 1;
        std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
        for (size_t i = 0; i < skills.size(); ++i) skills[i].skill = ReplicatedCombatSkill(i);
        auto snapshot = [&](uint64_t tick, uint64_t generation = 1) {
            return std::get<LatestWinsCombatSnapshot>(LatestWinsCombatSnapshot::create(
                *SessionId::fromValue(1), *SessionGeneration::fromValue(generation), *ServerTick::fromValue(tick),
                *CanonicalRevision::fromValue(tick), *PlayerId::fromValue(1), CombatRevision::initial(),
                100, 100, 100, 100, 100, 100, false, {}, skills, {}, {}, {}, {}, std::span(&pose, 1)));
        };
        auto now = [](uint64_t ns) { return MonotonicInstant::fromNanoseconds(ns); };
        timeline.observe(snapshot(100)); timeline.advance(now(0));
        pose.completion = .1f; timeline.observe(snapshot(103));
        timeline.advance(now(16'666'667));
        require(std::abs(timeline.sample(1,1)->completion - 1.f/60) < .00001f);
        timeline.advance(now(50'000'000));
        require(std::abs(timeline.sample(1,1)->completion - .05f) < .00001f);
        timeline.advance(now(1'000'000'000));
        require(timeline.sample(1,1)->completion == .1f); // Loss cannot finish a swing.
        pose.completion = .1f; timeline.observe(snapshot(106));
        timeline.advance(now(1'050'000'000));
        require(timeline.sample(1,1)->completion == .1f); // Committed pause.
        timeline.clear(); pose.bodyState = 2; pose.bodyAction = 20; pose.bodyFrame = 29;
        pose.bodyStop = 90; pose.loopStart = 10; pose.loopStop = 30;
        timeline.observe(snapshot(200)); timeline.advance(now(0));
        pose.bodyFrame = 12; timeline.observe(snapshot(203)); timeline.advance(now(50'000'000));
        require(std::abs(timeline.sample(1,1)->bodyFrame - 10.5f) < .0001f); // Wrap forward.
        pose.bodyState = 1; pose.bodyFrame = 0; pose.bodyStop = pose.loopStart = pose.loopStop = 0;
        pose.action = 11; pose.completion = .7f;
        timeline.observe(snapshot(300,2));
        require(timeline.sample(1,1)->action == 11 && timeline.sample(1,1)->completion == .7f);
        const auto wire = encodeLatestWinsCombatSnapshot(snapshot(300,2));
        require(std::get<LatestWinsCombatSnapshot>(decodeLatestWinsCombatSnapshot(wire)) == snapshot(300,2));
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "body-timeline")
    {
        ActorPresentationTimeline timeline;
        ActorPresentationSnapshot pose;
        pose.life = 1; pose.action = 10; pose.phase = 1;
        pose.group = "weapononehand"; pose.rate = 3;
        std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
        for (size_t i = 0; i < skills.size(); ++i) skills[i].skill = ReplicatedCombatSkill(i);
        const auto observe = [&](uint64_t tick, uint64_t generation = 1) {
            std::array<ActorPresentationSnapshot, 4> actors{pose, pose, pose, pose};
            actors[0].kind = actors[1].kind = 1;
            actors[2].kind = actors[3].kind = 2;
            actors[0].id = 1; actors[1].id = 2; actors[2].id = 9; actors[3].id = 10;
            const std::array combatActors{ActorCombatSnapshot{*ActorId::fromValue(9)},
                ActorCombatSnapshot{*ActorId::fromValue(10)}};
            const std::array combatPlayers{PlayerCombatSnapshot{*PlayerId::fromValue(2),
                CombatRevision::initial(), 100, 100, 100, 100, 100, 100}};
            const auto created = LatestWinsCombatSnapshot::create(
                *SessionId::fromValue(1), *SessionGeneration::fromValue(generation), *ServerTick::fromValue(tick),
                *CanonicalRevision::fromValue(tick), *PlayerId::fromValue(1), CombatRevision::initial(),
                100, 100, 100, 100, 100, 100, false, combatActors, skills, combatPlayers, {}, {}, {}, actors);
            require(std::holds_alternative<LatestWinsCombatSnapshot>(created));
            const auto& snapshot = std::get<LatestWinsCombatSnapshot>(created);
            timeline.observe(std::get<LatestWinsCombatSnapshot>(
                decodeLatestWinsCombatSnapshot(encodeLatestWinsCombatSnapshot(snapshot))));
        };
        const auto advance = [&](uint64_t ns) { timeline.advance(MonotonicInstant::fromNanoseconds(ns)); };
        const auto sample = [&] {
            const auto self = timeline.sample(1, 1);
            require(self.has_value());
            for (const auto [kind, id] : {std::pair{1u, 2u}, std::pair{2u, 9u}, std::pair{2u, 10u}})
            {
                const auto other = timeline.sample(uint8_t(kind), id);
                require(other && other->phase == self->phase && other->direction == self->direction
                    && other->completion == self->completion && other->bodyState == self->bodyState
                    && other->bodyFrame == self->bodyFrame && other->life == self->life);
            }
            return *self;
        };
        observe(100); advance(0);
        pose.completion = .4f; observe(104); advance(16'666'667);
        require(std::abs(sample().completion - .05f) < .0001f); // 60 FPS wind-up.
        advance(1'000'000'000);
        require(sample().completion == .4f); // Snapshot starvation holds.
        pose.phase = 2; pose.direction = 2; pose.completion = .1f; observe(108);
        advance(1'050'000'000);
        require(sample().phase == 1 && sample().direction == 0); // No early release or mode change.
        advance(1'200'000'000);
        require(sample().phase == 2 && sample().direction == 2);
        pose.phase = 3; pose.completion = .2f; observe(112);
        advance(1'400'000'000);
        require(sample().phase == 3); // Follow-through uses the committed mode.
        pose.bodyState = 4; pose.bodyAction = 120; pose.hitGroup = 1; pose.bodyFrame = 0;
        pose.bodyStop = 12; pose.phase = 4; observe(116);
        advance(1'600'000'000);
        require(sample().bodyState == 4 && sample().bodyFrame == 0);
        pose.bodyFrame = 4; observe(120); advance(1'650'000'000);
        require(std::abs(sample().bodyFrame - 1.5f) < .0001f); // Hit sampled between commits.
        advance(2'000'000'000);
        require(sample().bodyFrame == 4);
        pose.hitGroup = 2; pose.bodyFrame = 8; observe(124); advance(2'050'000'000);
        require(sample().bodyFrame == 4 && sample().hitGroup == 1); // Changed clip holds until committed.
        advance(2'200'000'000);
        require(sample().hitGroup == 2);
        pose.bodyState = 3; pose.bodyAction = 130; pose.hitGroup = 0;
        pose.bodyFrame = 29; pose.bodyStop = 90; pose.loopStart = 10; pose.loopStop = 30;
        observe(128); advance(2'400'000'000);
        require(sample().bodyState == 3 && sample().bodyFrame == 29); // Fall/knockdown.
        pose.bodyFrame = 12; observe(132); advance(2'450'000'000);
        require(std::abs(sample().bodyFrame - 10.125f) < .0001f); // Committed loop wrap.
        advance(3'000'000'000);
        require(sample().bodyFrame == 12); // Loss holds the down pose.
        pose.bodyFrame = 60; observe(136); advance(3'133'333'333);
        require(sample().bodyFrame == 60); // Get-up tail, after fatigue returned.
        pose.bodyFrame = 70; observe(140); advance(3'200'000'000);
        require(std::abs(sample().bodyFrame - 65.f) < .0001f); // Get-up tail has not completed.
        pose.bodyState = 1; pose.bodyAction = 0; pose.bodyFrame = 0; pose.bodyStop = 0;
        pose.loopStart = pose.loopStop = 0; observe(144); advance(3'400'000'000);
        require(sample().bodyState == 1);
        pose.dead = true; pose.phase = 0; pose.action = 0; pose.group = "death2";
        pose.bodyAction = 145; pose.bodyStop = 45;
        observe(148); advance(3'600'000'000);
        pose.bodyFrame = 4; observe(152); advance(3'650'000'000);
        require(sample().dead && std::abs(sample().bodyFrame - 1.5f) < .0001f);
        advance(4'000'000'000);
        require(sample().bodyFrame == 4); // Death starvation holds its committed pose.
        observe(156); advance(4'050'000'000);
        require(sample().bodyFrame == 4); // Inactive bodies cannot run a local death clock.
        pose.dead = false; pose.group = "weapononehand";
        pose.life = 2; pose.bodyState = 2; pose.bodyAction = 200; pose.bodyFrame = 8;
        pose.bodyStop = 90; observe(150, 2);
        require(sample().life == 2 && sample().bodyState == 2 && sample().bodyFrame == 8);
        std::cout << "PASS body-timeline: four actors, attack modes, hit, fall, loop, get-up, death, loss, reconnect\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "native-capabilities")
    {
        std::vector required{ nativeDoorCapability(), nativeStreamingCapability(),
            nativeLeveledActorsCapability(), nativeActorMotionCapability(), actorCastReplicationCapability(), actorCastLifecycleCapability(),
            playerSwingPresentationCapability(), knockoutPresentationCapability(), expandedCombatEffectsCapability(), actorPresentationCapability(),
            magicVisualReplicationCapability(), magicEffectVisualLoopsCapability(), playerLifeReplicationCapability(),
            committedDeathPresentationCapability(), spellApplicationPresentationCapability(), extendedSpellSourcesCapability(), playerAppearanceCapability() };
        std::ranges::sort(required);
        required.erase(std::unique(required.begin(), required.end()), required.end());
        const auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 10, 10));
        const auto server = std::get<CapabilityOffer>(CapabilityOffer::create(
            versions, {}, required, testContentManifestId()));
        require(std::holds_alternative<ServerHello>(negotiateClientHello(makeClientHello(testContentManifestId()), server)));
        std::vector oldCapabilities(required);
        std::erase(oldCapabilities, playerAppearanceCapability());
        oldCapabilities.push_back(characterCreationCapability());
        std::ranges::sort(oldCapabilities);
        const auto oldOffer = std::get<CapabilityOffer>(CapabilityOffer::create(
            versions, oldCapabilities, {}, testContentManifestId()));
        require(!std::holds_alternative<ServerHello>(negotiateClientHello(ClientHello::fromOffer(oldOffer), server)));
        std::cout << "PASS native-capabilities: current desktop admitted, missing player appearance rejected\n";
        return 0;
    }
    if (argc == 2 && (std::string_view(argv[1]) == "teleport-presentation"
        || std::string_view(argv[1]) == "inventory-stale-baselines"
        || std::string_view(argv[1]) == "inventory-pickup-barrier"
        || std::string_view(argv[1]) == "native-door-presentation"
        || std::string_view(argv[1]) == "travel-discontinuity-resync"
        || std::string_view(argv[1]) == "player-appearances"
        || std::string_view(argv[1]) == "player-respawn"))
    {
        teleportPresentation(std::string_view(argv[1]) == "inventory-pickup-barrier",
            std::string_view(argv[1]) == "native-door-presentation",
            std::string_view(argv[1]) == "travel-discontinuity-resync",
            std::string_view(argv[1]) == "player-appearances",
            std::string_view(argv[1]) == "player-respawn",
            std::string_view(argv[1]) == "inventory-stale-baselines");
        return 0;
    }

    const auto credentialDirectory = std::filesystem::temp_directory_path() / "tes3mp-openmw-player-credential-test";
    std::filesystem::remove_all(credentialDirectory);
    std::filesystem::create_directory(credentialDirectory);
    const auto credentialPath = credentialDirectory / "player.bin";
    std::array<std::byte, PlayerCredentialBytes> credentialBytes{};
    credentialBytes.fill(std::byte{ 0x5a });
    auto credentialStore = makeFilePlayerCredentialPersistence(credentialPath);
    require(credentialStore->store(std::move(*PlayerCredential::create(credentialBytes))));
    std::array<std::byte, PlayerCredentialBytes> storedCredential{};
    {
        std::ifstream stream(credentialPath, std::ios::binary);
        stream.read(reinterpret_cast<char*>(storedCredential.data()), storedCredential.size());
        require(stream && stream.peek() == std::char_traits<char>::eof());
    }
    require(storedCredential == credentialBytes);
#ifndef _WIN32
    const auto publicPermissions = std::filesystem::perms::group_all | std::filesystem::perms::others_all;
    require(
        (std::filesystem::status(credentialPath).permissions() & publicPermissions) == std::filesystem::perms::none);
#endif
    std::filesystem::remove(credentialPath);
    std::filesystem::create_directory(credentialPath);
    require(!credentialStore->store(std::move(*PlayerCredential::create(credentialBytes))));
    auto credentialTemporaryPath = credentialPath;
    credentialTemporaryPath += ".tmp";
    require(!std::filesystem::exists(credentialTemporaryPath));
    std::filesystem::remove_all(credentialDirectory);

    const auto endpoint = *ConnectionEndpoint::create("127.0.0.1", 25560);
    const auto timeouts = *SessionTimeoutPolicy::create(1'000'000, 1'000'000, 1'000'000);
    const auto outbound = *OutboundQueuePolicy::create(64, 512 * 1024, 8, 4, 8, 1, 4, 1, 8, 250);
    const ReconnectConfiguration reconnect{ endpoint, timeouts, outbound, testContentManifestId() };

    require(mapPlanarMovement(0, 0, 0).desiredVelocity() == LinearVelocity3(0, 0, 0));
    require(mapPlanarMovement(1, 0, 0).desiredVelocity() == LinearVelocity3(DesktopFixtureSpeedQuantaPerTick, 0, 0));
    require(mapPlanarMovement(0, 1, 0).desiredVelocity() == LinearVelocity3(0, DesktopFixtureSpeedQuantaPerTick, 0));
    require(mapPlanarMovement(1, 1, 0).desiredVelocity() == LinearVelocity3(2896, 2896, 0));
    require(mapPlanarMovement(0, 1, std::numbers::pi / 2).desiredVelocity()
        == LinearVelocity3(DesktopFixtureSpeedQuantaPerTick, 0, 0));
    require(
        mapPlanarMovement(0.5 / DesktopFixtureSpeedQuantaPerTick, 0, 0).desiredVelocity() == LinearVelocity3(0, 0, 0));
    require(
        mapPlanarMovement(1.5 / DesktopFixtureSpeedQuantaPerTick, 0, 0).desiredVelocity() == LinearVelocity3(2, 0, 0));
    require(
        mapPlanarMovement(std::numeric_limits<double>::infinity(), 1, 0).desiredVelocity() == LinearVelocity3(0, 0, 0));

    MotionMetrics motionMetrics;
    RemoteMotionBuffer remote(motionMetrics);
    require(remote.observe(remoteSample(0, 1, 0), MonotonicInstant::fromNanoseconds(0)));
    require(remote.observe(remoteSample(1, 2, 4096), MonotonicInstant::fromNanoseconds(33'333'333)));
    require(remote.observe(remoteSample(2, 3, 8192), MonotonicInstant::fromNanoseconds(66'666'667)));
    auto pose = remote.advance(MonotonicInstant::fromNanoseconds(83'333'334));
    require(pose && std::abs(pose->x - 2048.0) < 1.0);
    pose = remote.advance(MonotonicInstant::fromNanoseconds(100'000'000));
    require(pose && std::abs(pose->x - 4096.0) < 1.0);
    require(remote.observe(remoteSample(3, 4, 12'288), MonotonicInstant::fromNanoseconds(100'000'000)));
    require(remote.observe(remoteSample(4, 5, 16'384), MonotonicInstant::fromNanoseconds(133'333'334)));
    require(remote.sampleCount() == MaximumRemoteMotionSamples);

    RemoteMotionBuffer adaptive(motionMetrics);
    require(adaptive.observe(remoteSample(0, 1, 0), MonotonicInstant::fromNanoseconds(0)));
    require(adaptive.observe(remoteSample(1, 2, 4096), MonotonicInstant::fromNanoseconds(33'333'333)));
    require(adaptive.playbackDelayTicks() == RemotePlaybackDelayFloorTicks);
    require(adaptive.observe(remoteSample(2, 3, 8192), MonotonicInstant::fromNanoseconds(100'000'000)));
    require(adaptive.playbackDelayTicks() == RemotePlaybackDelayCeilingTicks);
    for (std::uint64_t tick = 3; tick < 7; ++tick)
        require(adaptive.observe(remoteSample(tick, tick + 2, static_cast<std::int64_t>(tick * 4096)),
            MonotonicInstant::fromNanoseconds(100'000'000 + (tick - 2) * 33'333'333)));
    require(adaptive.playbackDelayTicks() == RemotePlaybackDelayFloorTicks);

    auto locomotionPose = *remote.advance(MonotonicInstant::fromNanoseconds(166'666'667));
    require(remoteLocomotionAnimation(locomotionPose) == RemoteLocomotionAnimation::WalkRight);
    locomotionPose.velocity = LinearVelocity3(0, 0, 0);
    locomotionPose.locomotionMode = LocomotionMode::Sneak;
    require(remoteLocomotionAnimation(locomotionPose) == RemoteLocomotionAnimation::SneakIdle);
    locomotionPose.velocity = LinearVelocity3(0, 4096, 0);
    locomotionPose.locomotionMode = LocomotionMode::Run;
    require(remoteLocomotionAnimation(locomotionPose) == RemoteLocomotionAnimation::RunForward);
    locomotionPose.locomotionMode = LocomotionMode::Jump;
    require(remoteLocomotionAnimation(locomotionPose) == RemoteLocomotionAnimation::Jump);
    require(remote.observe(remoteSample(5, 6, 20'480), MonotonicInstant::fromNanoseconds(166'666'667)));
    require(remote.sampleCount() == MaximumRemoteMotionSamples);

    MotionMetrics extrapolationMetrics;
    RemoteMotionBuffer extrapolation(extrapolationMetrics);
    require(extrapolation.observe(remoteSample(0, 1, 0), MonotonicInstant::fromNanoseconds(0)));
    require(extrapolation.observe(remoteSample(1, 2, 4096), MonotonicInstant::fromNanoseconds(0)));
    require(extrapolation.observe(remoteSample(2, 3, 8192), MonotonicInstant::fromNanoseconds(0)));
    pose = extrapolation.advance(MonotonicInstant::fromNanoseconds(166'666'667));
    require(pose && std::abs(pose->x - 20'480.0) < 1.0);
    const auto held = extrapolation.advance(MonotonicInstant::fromNanoseconds(500'000'000));
    require(held && std::abs(held->x - pose->x) < 1.0);
    require(extrapolationMetrics.has(RemoteMotionMetricKey::SnapshotAgeNanoseconds));
    require(extrapolationMetrics.has(RemoteMotionMetricKey::BufferDepth));
    require(extrapolationMetrics.has(RemoteMotionMetricKey::ExtrapolationNanoseconds));

    MotionMetrics correctionMetrics;
    RemoteMotionBuffer correction(correctionMetrics);
    require(correction.observe(remoteSample(0, 1, 0), MonotonicInstant::fromNanoseconds(0)));
    require(correction.observe(remoteSample(1, 2, 4096), MonotonicInstant::fromNanoseconds(0)));
    require(correction.observe(remoteSample(2, 3, 8192), MonotonicInstant::fromNanoseconds(0)));
    pose = correction.advance(MonotonicInstant::fromNanoseconds(100'000'000));
    require(pose && std::abs(pose->x - 12'288.0) < 1.0);
    require(correction.observe(remoteSample(2, 4, 9216), MonotonicInstant::fromNanoseconds(100'000'000)));
    const auto continuous = correction.advance(MonotonicInstant::fromNanoseconds(100'000'000));
    require(continuous && std::abs(continuous->x - pose->x) < 1.0);
    const auto corrected = correction.advance(MonotonicInstant::fromNanoseconds(166'666'667));
    require(corrected && std::abs(corrected->x - 21'504.0) < 1.0);
    require(correctionMetrics.has(RemoteMotionMetricKey::CorrectionDistanceQuanta));

    const auto snapsBefore = correctionMetrics.count(RemoteMotionMetricKey::HardSnaps);
    require(correction.observe(remoteSample(2, 5, 40'000), MonotonicInstant::fromNanoseconds(166'666'667)));
    const auto snapped = correction.advance(MonotonicInstant::fromNanoseconds(166'666'667));
    require(snapped && snapped->x > corrected->x + RemoteHardSnapDistanceQuanta);
    require(correctionMetrics.count(RemoteMotionMetricKey::HardSnaps) == snapsBefore + 1);
    require(correction.observe(remoteSample(3, 6, 50'000, 0, 2), MonotonicInstant::fromNanoseconds(200'000'000)));
    require(correction.sampleCount() == 1);
    const auto discontinuity = correction.advance(MonotonicInstant::fromNanoseconds(200'000'000));
    require(discontinuity && discontinuity->x == 50'000.0);
    correction.clear();
    require(correction.sampleCount() == 0 && !correction.advance(MonotonicInstant::fromNanoseconds(300'000'000)));

    MotionMetrics clockMetrics;
    RemoteMotionBuffer clockRegression(clockMetrics);
    require(clockRegression.observe(remoteSample(0, 1, 0), MonotonicInstant::fromNanoseconds(0)));
    require(clockRegression.observe(remoteSample(1, 2, 4096), MonotonicInstant::fromNanoseconds(0)));
    require(clockRegression.observe(remoteSample(2, 3, 8192), MonotonicInstant::fromNanoseconds(0)));
    const auto beforeRegression = clockRegression.advance(MonotonicInstant::fromNanoseconds(33'333'334));
    const auto afterRegression = clockRegression.advance(MonotonicInstant::fromNanoseconds(20'000'000));
    require(beforeRegression && afterRegression && std::abs(beforeRegression->x - afterRegression->x) < 1.0);

    DroppingMotionMetrics droppingMetrics;
    RemoteMotionBuffer dropsDoNotChangePresentation(droppingMetrics);
    require(dropsDoNotChangePresentation.observe(remoteSample(0, 1, 7), MonotonicInstant::fromNanoseconds(0)));
    require(dropsDoNotChangePresentation.advance(MonotonicInstant::fromNanoseconds(0))->x == 7.0);

    require(movementCorrectionDistanceQuanta(Position3(3, 4, 0), 0, 0, 0) == 5);
    require(movementCorrectionDistanceQuanta(Position3(0, 0, 0), std::numeric_limits<double>::infinity(), 0, 0)
        == std::numeric_limits<std::uint64_t>::max());

    MotionMetrics trackerMetrics;
    MotionIntentTracker motion(&trackerMetrics);
    const auto moving = LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(10, 0, 0));
    const auto stopped = LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0));
    motion.sample(moving, MonotonicInstant::fromNanoseconds(90));
    require(motion.next(LinearVelocity3(0, 0, 0)).has_value());
    require(motion.markQueued(CommandSequence::initial(), moving, MonotonicInstant::fromNanoseconds(100))
        && motion.pending());
    motion.sample(stopped, MonotonicInstant::fromNanoseconds(125));
    require(!motion.next(LinearVelocity3(0, 0, 0)));
    motion.observeAcknowledgement(CommandSequence::initial(), MonotonicInstant::fromNanoseconds(175));
    require(!motion.pending());
    require(trackerMetrics.has(MovementMetricKey::CommandAcknowledgementNanoseconds));
    require(motion.next(LinearVelocity3(10, 0, 0))->desiredVelocity() == LinearVelocity3(0, 0, 0));
    require(motion.markQueued(*CommandSequence::initial().next(), stopped, MonotonicInstant::fromNanoseconds(200)));
    motion.observeAcknowledgement(*CommandSequence::initial().next(), MonotonicInstant::fromNanoseconds(300));
    require(!motion.next(LinearVelocity3(0, 0, 0)));
    require(trackerMetrics.has(MovementMetricKey::StopAcknowledgementNanoseconds));
    require(trackerMetrics.maximum(MovementMetricKey::StopAcknowledgementNanoseconds) == 175);

    PoseEvidenceTracker poseEvidence(&trackerMetrics);
    poseEvidence.observe(value<EntityId>(9), AuthorityEpoch::initial(), PoseSampleSequence::initial(),
        MonotonicInstant::fromNanoseconds(400));
    require(poseEvidence.poseWeight(value<EntityId>(9), AuthorityEpoch::initial(),
                MonotonicInstant::fromNanoseconds(400 + RemotePoseFreshNanoseconds))
        == 1.0);
    const double blendingPoseWeight = poseEvidence.poseWeight(value<EntityId>(9), AuthorityEpoch::initial(),
        MonotonicInstant::fromNanoseconds(400 + RemotePoseFreshNanoseconds + RemotePoseFallbackBlendNanoseconds / 2));
    require(blendingPoseWeight > 0.49 && blendingPoseWeight < 0.51);
    require(
        poseEvidence.poseWeight(value<EntityId>(9), AuthorityEpoch::initial(),
            MonotonicInstant::fromNanoseconds(400 + RemotePoseFreshNanoseconds + RemotePoseFallbackBlendNanoseconds))
        == 0.0);
    require(
        poseEvidence.poseWeight(value<EntityId>(10), AuthorityEpoch::initial(), MonotonicInstant::fromNanoseconds(400))
        == 0.0);
    poseEvidence.advance(MonotonicInstant::fromNanoseconds(425));
    poseEvidence.observe(value<EntityId>(9), AuthorityEpoch::initial(), value<PoseSampleSequence>(3),
        MonotonicInstant::fromNanoseconds(450));
    require(trackerMetrics.has(MovementMetricKey::PoseAgeNanoseconds));
    require(trackerMetrics.has(MovementMetricKey::PoseLostSamples));
    const auto poseAges = trackerMetrics.count(MovementMetricKey::PoseAgeNanoseconds);
    poseEvidence.retain({});
    poseEvidence.advance(MonotonicInstant::fromNanoseconds(500));
    require(trackerMetrics.count(MovementMetricKey::PoseAgeNanoseconds) == poseAges);
    poseEvidence.clear();

    BoundedMovementMetricSink bounded(1);
    require(bounded.tryRecord({ MovementMetricKey::BufferDepth, 3 }) == ObservationResult::Accepted);
    require(bounded.tryRecord({ MovementMetricKey::BufferDepth, 4 }) == ObservationResult::Dropped);
    require((bounded.summary(MovementMetricKey::BufferDepth) == MovementMetricSummary{ 1, 3, 3, 3 }));
    require(bounded.acceptedCount() == 1 && bounded.droppedCount() == 1
        && std::string_view(movementMetricName(MovementMetricKey::BufferDepth)) == "remote_buffer_depth");

    {
        const std::array<GlobalVariableCatalogEntry, 0> globals{};
        const auto globalCatalog = GlobalVariableCatalog::create(globals).value();
        const std::array quests{ QuestCatalogEntry{
            value<QuestId>(10), value<QuestStage>(0), { value<QuestStage>(0), value<QuestStage>(20) } } };
        const std::array journal{ JournalCatalogEntry{
            value<JournalEntryId>(100), value<QuestId>(10), value<QuestStage>(20) } };
        const auto catalog = QuestJournalCatalog::create(testContentManifestId(), quests, journal).value();
        CanonicalWorldTimeState time;
        auto committed = CanonicalWorldState::initial(time, globalCatalog, catalog).value();
        auto quest = setCanonicalQuestStage(committed, value<PlayerId>(1), value<QuestId>(10), QuestRevision::initial(),
            value<QuestStage>(20), value<ServerTick>(3));
        committed = std::get<CanonicalWorldState>(std::move(quest));
        auto entry = addCanonicalJournalEntry(committed, value<PlayerId>(1), value<QuestId>(10),
            JournalRevision::initial(), value<JournalEntryId>(100), value<ServerTick>(3));
        committed = std::get<CanonicalWorldState>(std::move(entry));
        Presentation questPresentation;
        require(applyCommittedQuestJournal(
                    questPresentation, committed, value<PlayerId>(1), MonotonicInstant::fromNanoseconds(1))
            == ProviderResult::Accepted);
        require(questPresentation.questJournals == 1 && questPresentation.lastQuestCatalogSize == 1
            && questPresentation.lastQuestJournal && questPresentation.lastQuestJournal->quests.size() == 1
            && questPresentation.lastQuestJournal->journal.size() == 1);
    }

    Input input;
    auto intent = input.sampleCurrentIntent();
    require(input.calls == 1 && intent && intent->desiredVelocity() == TES3MP::LinearVelocity3(1, 2, 3));
    Presentation presentation;
    Status status;
    Coordinator coordinator;
    coordinator.frame(0.25f);
    require(coordinator.calls == 1 && coordinator.lastDuration == 0.25f);
    require(!TES3MP::OpenMWAdapter::makeCoordinator({}, {}, {}, reconnect, input, presentation, status));

    auto transport = std::make_unique<IdleTransport>();
    auto* transportObserver = transport.get();
    auto clock = std::make_unique<Clock>();
    auto created = ClientSessionRuntime::create(*transport, *clock, timeouts, SessionGeneration::initial(), outbound);
    auto runtime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(created));
    auto liveCoordinator = makeCoordinator(
        std::move(transport), std::move(clock), std::move(runtime), reconnect, input, presentation, status);
    require(static_cast<bool>(liveCoordinator));
    liveCoordinator->frame(0.01f);
    require(presentation.advances == 0);
    transportObserver->failPoll = true;
    liveCoordinator->frame(0.01f);
    require(presentation.clears == 1 && status.last == ConnectionStatus::Disconnected);
    require(liveCoordinator->confirmedCharacterProfile() == nullptr);
    liveCoordinator.reset();
    require(presentation.clears == 2);

    Input rejectedInput;
    Presentation rejectedPresentation;
    Status rejectedStatus;
    auto rejectedTransport = std::make_unique<IdleTransport>();
    auto* rejectedTransportObserver = rejectedTransport.get();
    rejectedTransportObserver->acceptConnections = true;
    auto rejectedClock = std::make_unique<Clock>();
    auto rejectedCreated = ClientSessionRuntime::create(
        *rejectedTransport, *rejectedClock, timeouts, SessionGeneration::initial(), outbound);
    auto rejectedRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(rejectedCreated));
    auto rejectedVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 3));
    auto rejectedClientOffer
        = std::get<CapabilityOffer>(CapabilityOffer::create(rejectedVersions, {}, {}, testContentManifestId()));
    auto rejectedMaterial = AuthenticationMaterial::create({});
    require(rejectedRuntime->start(endpoint, ClientHello::fromOffer(std::move(rejectedClientOffer)),
                AuthenticationRequest::join(std::move(*rejectedMaterial)))
        == HeadlessClientResult::Accepted);
    auto rejectedCoordinator = makeCoordinator(std::move(rejectedTransport), std::move(rejectedClock),
        std::move(rejectedRuntime), reconnect, rejectedInput, rejectedPresentation, rejectedStatus);
    rejectedCoordinator->frame(0.01f);
    std::array<std::byte, ContentManifestIdBytes> mismatchedManifestBytes{};
    mismatchedManifestBytes.fill(std::byte{ 1 });
    const auto mismatchedManifest = *ContentManifestId::fromBytes(mismatchedManifestBytes);
    auto serverVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 3));
    auto serverOffer
        = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(serverVersions), {}, {}, mismatchedManifest));
    auto clientVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 3));
    auto clientOffer = std::get<CapabilityOffer>(
        CapabilityOffer::create(std::move(clientVersions), {}, {}, testContentManifestId()));
    const auto negotiation = negotiateClientHello(ClientHello::fromOffer(std::move(clientOffer)), serverOffer);
    require(std::holds_alternative<SessionRejected>(negotiation));
    auto rejectionFrame = encodeProtocolFrame(MessageClass::SessionControl, MessageKind::SessionRejected,
        encodeSessionRejected(std::get<SessionRejected>(negotiation)));
    rejectedTransportObserver->inbound.push_back(
        { TransportChannel::ReliableOrdered, std::get<std::vector<std::byte>>(std::move(rejectionFrame)) });
    rejectedCoordinator->frame(0.01f);
    require(rejectedStatus.last == ConnectionStatus::ContentManifestMismatch
        && rejectedCoordinator->multiplayerState() == MultiplayerState::Failed);

    Input authRejectedInput;
    Presentation authRejectedPresentation;
    Status authRejectedStatus;
    auto authRejectedTransport = std::make_unique<IdleTransport>();
    auto* authRejectedTransportObserver = authRejectedTransport.get();
    authRejectedTransportObserver->acceptConnections = true;
    auto authRejectedClock = std::make_unique<Clock>();
    auto authRejectedCreated = ClientSessionRuntime::create(
        *authRejectedTransport, *authRejectedClock, timeouts, SessionGeneration::initial(), outbound);
    auto authRejectedRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(authRejectedCreated));
    auto authRejectedVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 3));
    auto authRejectedClientOffer
        = std::get<CapabilityOffer>(CapabilityOffer::create(authRejectedVersions, {}, {}, testContentManifestId()));
    const std::array dummyPasswordBytes{ std::byte{ 1 } };
    auto authRejectedMaterial = AuthenticationMaterial::create(dummyPasswordBytes);
    require(authRejectedMaterial
        && authRejectedRuntime->start(endpoint, ClientHello::fromOffer(std::move(authRejectedClientOffer)),
               AuthenticationRequest::join(std::move(*authRejectedMaterial)))
            == HeadlessClientResult::Accepted);
    auto authRejectedCoordinator = makeCoordinator(std::move(authRejectedTransport), std::move(authRejectedClock),
        std::move(authRejectedRuntime), reconnect, authRejectedInput, authRejectedPresentation, authRejectedStatus);
    authRejectedCoordinator->frame(0.01f);
    authRejectedTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
        encodeServerHello(serverHello()), TransportChannel::ReliableOrdered);
    authRejectedCoordinator->frame(0.01f);
    authRejectedTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationRejected,
        encodeAuthenticationRejected({ AuthenticationPublicRejection::Denied }), TransportChannel::ReliableOrdered);
    authRejectedTransportObserver->failPoll = true;
    authRejectedCoordinator->frame(0.01f);
    require(authRejectedStatus.last == ConnectionStatus::AuthenticationRejected
        && authRejectedCoordinator->multiplayerState() == MultiplayerState::Failed);

    Input concurrentProtocolRejectedInput;
    Presentation concurrentProtocolRejectedPresentation;
    Status concurrentProtocolRejectedStatus;
    auto concurrentProtocolRejectedTransport = std::make_unique<IdleTransport>();
    auto* concurrentProtocolRejectedTransportObserver = concurrentProtocolRejectedTransport.get();
    concurrentProtocolRejectedTransportObserver->acceptConnections = true;
    auto concurrentProtocolRejectedClock = std::make_unique<Clock>();
    auto concurrentProtocolRejectedCreated = ClientSessionRuntime::create(*concurrentProtocolRejectedTransport,
        *concurrentProtocolRejectedClock, timeouts, SessionGeneration::initial(), outbound);
    auto concurrentProtocolRejectedRuntime
        = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(concurrentProtocolRejectedCreated));
    auto concurrentProtocolRejectedVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 3));
    auto concurrentProtocolRejectedOffer = std::get<CapabilityOffer>(
        CapabilityOffer::create(std::move(concurrentProtocolRejectedVersions), {}, {}, testContentManifestId()));
    auto concurrentProtocolRejectedPassword = AuthenticationMaterial::create(dummyPasswordBytes);
    require(concurrentProtocolRejectedPassword
        && concurrentProtocolRejectedRuntime->start(endpoint,
               ClientHello::fromOffer(std::move(concurrentProtocolRejectedOffer)),
               AuthenticationRequest::join(std::move(*concurrentProtocolRejectedPassword)))
            == HeadlessClientResult::Accepted);
    auto concurrentProtocolRejectedCoordinator = makeCoordinator(std::move(concurrentProtocolRejectedTransport),
        std::move(concurrentProtocolRejectedClock), std::move(concurrentProtocolRejectedRuntime), reconnect,
        concurrentProtocolRejectedInput, concurrentProtocolRejectedPresentation, concurrentProtocolRejectedStatus);
    concurrentProtocolRejectedCoordinator->frame(0.01f);
    auto concurrentRejectionFrame = encodeProtocolFrame(MessageClass::SessionControl, MessageKind::SessionRejected,
        encodeSessionRejected(std::get<SessionRejected>(negotiation)));
    concurrentProtocolRejectedTransportObserver->inbound.push_back(
        { TransportChannel::ReliableOrdered, std::get<std::vector<std::byte>>(std::move(concurrentRejectionFrame)) });
    concurrentProtocolRejectedTransportObserver->failPoll = true;
    concurrentProtocolRejectedCoordinator->frame(0.01f);
    require(concurrentProtocolRejectedStatus.last == ConnectionStatus::ContentManifestMismatch
        && concurrentProtocolRejectedCoordinator->multiplayerState() == MultiplayerState::Failed);

    Input reconnectInput;
    Presentation reconnectPresentation;
    Status reconnectStatus;
    DisconnectOnce disconnect;
    PoseInput poseInput;
    auto reconnectTransport = std::make_unique<IdleTransport>();
    auto* reconnectTransportObserver = reconnectTransport.get();
    reconnectTransportObserver->acceptConnections = true;
    auto reconnectClock = std::make_unique<Clock>();
    auto* reconnectClockObserver = reconnectClock.get();
    auto reconnectCreated = ClientSessionRuntime::create(
        *reconnectTransport, *reconnectClock, timeouts, SessionGeneration::initial(), outbound);
    auto reconnectRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(reconnectCreated));
    auto versions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 2));
    const std::array poseCapabilities{ vrPoseCapability(), actorReplicationCapability() };
    auto offer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(versions), poseCapabilities, {}));
    const std::array passwordBytes{ std::byte{ 1 } };
    auto password = AuthenticationMaterial::create(passwordBytes);
    require(password
        && reconnectRuntime->start(
               endpoint, ClientHello::fromOffer(std::move(offer)), AuthenticationRequest::join(std::move(*password)))
            == HeadlessClientResult::Accepted);
    auto credentialPersistence = std::make_unique<RecordingPlayerCredentialPersistence>();
    auto* credentialPersistenceObserver = credentialPersistence.get();
    auto reconnectCoordinator = makeCoordinator(std::move(reconnectTransport), std::move(reconnectClock),
        std::move(reconnectRuntime), reconnect, reconnectInput, reconnectPresentation, reconnectStatus, &disconnect,
        &poseInput, std::move(credentialPersistence), &trackerMetrics);
    reconnectCoordinator->frame(0.01f);
    auto helloPayload = encodeServerHello(serverHello(true, true));
    reconnectTransportObserver->enqueue(
        MessageClass::SessionControl, MessageKind::ServerHello, helloPayload, TransportChannel::ReliableOrdered);
    reconnectCoordinator->frame(0.01f);
    auto initialAccepted = accepted(std::byte{ 2 }, 2 * MinimumResumeTokenLifetimeMilliseconds, true);
    auto initialAcceptedPayload = encodeAuthenticationAccepted(initialAccepted);
    reconnectTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        initialAcceptedPayload, TransportChannel::ReliableOrdered);
    reconnectTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial(), true)),
        TransportChannel::ReliableOrdered);
    auto initialSnapshot = selfSnapshot(SessionGeneration::initial(), true);
    auto initialSnapshotPayload = encodeLatestWinsSnapshot(initialSnapshot);
    reconnectTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        initialSnapshotPayload, TransportChannel::LatestWins);
    reconnectTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableActorInterestBaseline,
        encodeReliableActorInterestBaseline(actorBaseline(SessionGeneration::initial(), 1, 1)),
        TransportChannel::ReliableOrdered);
    reconnectTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsActorSnapshot,
        encodeLatestWinsActorSnapshot(actorSnapshot(SessionGeneration::initial(), 1, 1)), TransportChannel::LatestWins);
    const auto zero = Turn32::fromValue(0);
    const auto head = VrTrackedTransform(*VrPoseOffset3::create(4, 5, 6), Orientation3(zero, zero, zero));
    const auto remotePose = ServerVrPoseSnapshot(value<SessionId>(1), SessionGeneration::initial(), value<PlayerId>(2),
        value<SessionId>(1), SessionGeneration::initial(), value<EntityId>(2), AuthorityEpoch::initial(),
        PoseSampleSequence::initial(), head, std::nullopt, std::nullopt);
    reconnectTransportObserver->enqueue(MessageClass::PresentationSample, MessageKind::ServerVrPoseSnapshot,
        encodeServerVrPoseSnapshot(remotePose), TransportChannel::PresentationLatest);
    reconnectCoordinator->frame(0.01f);
    require(reconnectPresentation.calls == 1 && reconnectPresentation.actors == 1 && reconnectPresentation.poses == 1
        && reconnectPresentation.poseFallbacks == 1 && reconnectPresentation.lastPoseWeight == 1.0
        && poseInput.calls == 1 && credentialPersistenceObserver->calls == 1
        && credentialPersistenceObserver->bytes.front() == std::byte{ 2 });
    require(trackerMetrics.has(MovementMetricKey::PoseAgeNanoseconds));
    require(reconnectTransportObserver->sentChannel == TransportChannel::PresentationLatest);
    const auto sentPoseFrame = decodeProtocolFrame(reconnectTransportObserver->sent);
    require(std::holds_alternative<DecodedFrame>(sentPoseFrame)
        && std::get<DecodedFrame>(sentPoseFrame).messageKind() == MessageKind::ClientVrPoseSample);

    reconnectTransportObserver->acceptConnections = false;
    reconnectCoordinator->frame(0.01f);
    require(reconnectPresentation.clears == 1 && reconnectStatus.last == ConnectionStatus::Reconnecting);
    reconnectTransportObserver->acceptConnections = true;
    reconnectClockObserver->nanoseconds = 999'999'999;
    reconnectCoordinator->frame(0.01f);
    require(!reconnectTransportObserver->pendingAttempt && reconnectTransportObserver->nextConnection == 2);
    reconnectClockObserver->nanoseconds = 1'000'000'000;
    reconnectCoordinator->frame(0.01f);
    require(reconnectTransportObserver->pendingAttempt && reconnectTransportObserver->nextConnection == 2);
    reconnectCoordinator->frame(0.01f);
    reconnectTransportObserver->enqueue(
        MessageClass::SessionControl, MessageKind::ServerHello, helloPayload, TransportChannel::ReliableOrdered);
    reconnectCoordinator->frame(0.01f);
    auto sentResumeFrame = decodeProtocolFrame(reconnectTransportObserver->sent);
    require(std::holds_alternative<DecodedFrame>(sentResumeFrame));
    auto sentResume = decodeAuthenticationRequest(std::get<DecodedFrame>(sentResumeFrame).payload());
    require(std::holds_alternative<AuthenticationRequest>(sentResume)
        && std::get<AuthenticationRequest>(std::move(sentResume)).kind() == AuthenticationCredentialKind::ResumeToken);
    auto rotatedAccepted = accepted(std::byte{ 3 });
    auto rotatedAcceptedPayload = encodeAuthenticationAccepted(rotatedAccepted);
    reconnectTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        rotatedAcceptedPayload, TransportChannel::ReliableOrdered);
    reconnectTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(*SessionGeneration::initial().next(), true)),
        TransportChannel::ReliableOrdered);
    auto resumedSnapshot = selfSnapshot(*SessionGeneration::initial().next(), true);
    auto resumedSnapshotPayload = encodeLatestWinsSnapshot(resumedSnapshot);
    reconnectTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        resumedSnapshotPayload, TransportChannel::LatestWins);
    reconnectTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableActorInterestBaseline,
        encodeReliableActorInterestBaseline(actorBaseline(*SessionGeneration::initial().next(), 1, 1)),
        TransportChannel::ReliableOrdered);
    reconnectTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsActorSnapshot,
        encodeLatestWinsActorSnapshot(actorSnapshot(*SessionGeneration::initial().next(), 1, 1)),
        TransportChannel::LatestWins);
    reconnectCoordinator->frame(0.01f);
    require(reconnectPresentation.calls == 2 && reconnectPresentation.actors == 2
        && reconnectPresentation.poseFallbacks == 2 && reconnectPresentation.lastPoseWeight == 0.0
        && reconnectStatus.last == ConnectionStatus::Resumed);

    disconnect.resyncPending = true;
    const auto sentBeforeResync = reconnectTransportObserver->sentFrames.size();
    reconnectCoordinator->frame(0.01f);
    bool sentResync = false;
    for (std::size_t index = sentBeforeResync; index < reconnectTransportObserver->sentFrames.size(); ++index)
    {
        const auto decoded = decodeProtocolFrame(reconnectTransportObserver->sentFrames[index]);
        sentResync = sentResync
            || (std::holds_alternative<DecodedFrame>(decoded)
                && std::get<DecodedFrame>(decoded).messageKind() == MessageKind::SessionResyncRequest);
    }
    require(sentResync && disconnect.resyncCompletions == 0);
    reconnectTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableActorInterestBaseline,
        encodeReliableActorInterestBaseline(actorBaseline(*SessionGeneration::initial().next(), 1, 2)),
        TransportChannel::ReliableOrdered);
    reconnectTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsActorSnapshot,
        encodeLatestWinsActorSnapshot(actorSnapshot(*SessionGeneration::initial().next(), 1, 2)),
        TransportChannel::LatestWins);
    reconnectCoordinator->frame(0.01f);
    require(disconnect.resyncCompletions == 0 && reconnectPresentation.calls == 2 && reconnectPresentation.actors == 3);
    reconnectTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(*SessionGeneration::initial().next(), true, 1, 1)),
        TransportChannel::ReliableOrdered);
    reconnectTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(*SessionGeneration::initial().next(), true, 1, 1)),
        TransportChannel::LatestWins);
    reconnectCoordinator->frame(0.01f);
    require(disconnect.resyncCompletions == 1 && reconnectPresentation.calls == 3 && reconnectPresentation.actors == 4);

    // Verify unnegotiated interactive object capability does not queue commands or capture interactions
    const auto sentBeforeUnneg = reconnectTransportObserver->sentFrames.size();
    const auto unnegInteractionsBefore = reconnectInput.interactionCalls;
    reconnectInput.nextInteraction = ObjectInteractionCapture{ *InteractiveObjectId::fromValue(101),
        CellId::interior(value<CellSpaceId>(7)), Position3(100, 200, 300), *ObjectRevision::fromValue(1) };
    reconnectCoordinator->frame(0.01f);
    require(reconnectInput.interactionCalls == unnegInteractionsBefore);
    for (std::size_t index = sentBeforeUnneg; index < reconnectTransportObserver->sentFrames.size(); ++index)
    {
        const auto decoded = decodeProtocolFrame(reconnectTransportObserver->sentFrames[index]);
        if (std::holds_alternative<DecodedFrame>(decoded))
        {
            require(std::get<DecodedFrame>(decoded).messageKind() != MessageKind::ClientInteractObjectCommand);
        }
    }

    Input objInput;
    Presentation objPresentation;
    Status objStatus;
    DisconnectOnce objDisconnect;
    objDisconnect.pending = false;
    auto objTransport = std::make_unique<IdleTransport>();
    auto* objTransportObserver = objTransport.get();
    objTransportObserver->acceptConnections = true;
    auto objClock = std::make_unique<Clock>();
    auto objCreated
        = ClientSessionRuntime::create(*objTransport, *objClock, timeouts, SessionGeneration::initial(), outbound);
    auto objRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(objCreated));
    auto objVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 2));
    const std::array objCapabilities{ interactiveObjectReplicationCapability() };
    auto objOffer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(objVersions), objCapabilities, {}));
    auto objPassword = AuthenticationMaterial::create(passwordBytes);
    require(objPassword
        && objRuntime->start(endpoint, ClientHello::fromOffer(std::move(objOffer)),
               AuthenticationRequest::join(std::move(*objPassword)))
            == HeadlessClientResult::Accepted);
    auto objCoordinator = makeCoordinator(std::move(objTransport), std::move(objClock), std::move(objRuntime),
        reconnect, objInput, objPresentation, objStatus, &objDisconnect);
    require(static_cast<bool>(objCoordinator));
    auto objHello = encodeServerHello(serverHello(false, false, true));
    objTransportObserver->enqueue(
        MessageClass::SessionControl, MessageKind::ServerHello, objHello, TransportChannel::ReliableOrdered);
    objCoordinator->frame(0.01f);
    auto objAccepted = accepted(std::byte{ 5 });
    objTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(objAccepted), TransportChannel::ReliableOrdered);
    objTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial(), true, 1, 1)),
        TransportChannel::ReliableOrdered);
    objTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial(), true, 1, 1)), TransportChannel::LatestWins);
    objTransportObserver->enqueue(MessageClass::ReliableOperation,
        MessageKind::ReliableInteractiveObjectInterestBaseline,
        encodeReliableInteractiveObjectInterestBaseline(interactiveObjectBaseline(SessionGeneration::initial(), 1, 1)),
        TransportChannel::ReliableOrdered);
    objCoordinator->frame(0.01f);
    require(objPresentation.calls == 1 && objPresentation.interactiveObjects == 1);
    require(
        objPresentation.observedObjectRevision(*InteractiveObjectId::fromValue(101)) == *ObjectRevision::fromValue(1));

    // Test queueing object activation when capability is negotiated
    objInput.nextInteraction = ObjectInteractionCapture{ *InteractiveObjectId::fromValue(101),
        CellId::interior(value<CellSpaceId>(7)), Position3(100, 200, 300), *ObjectRevision::fromValue(1) };
    const auto sentBeforeInteract = objTransportObserver->sentFrames.size();
    objCoordinator->frame(0.01f);
    require(objInput.interactionCalls >= 1);
    require(objTransportObserver->sentFrames.size() > sentBeforeInteract);

    bool foundInteractCommand = false;
    for (std::size_t index = sentBeforeInteract; index < objTransportObserver->sentFrames.size(); ++index)
    {
        const auto decoded = decodeProtocolFrame(objTransportObserver->sentFrames[index]);
        if (std::holds_alternative<DecodedFrame>(decoded))
        {
            const auto& frame = std::get<DecodedFrame>(decoded);
            if (frame.messageKind() == MessageKind::ClientInteractObjectCommand)
            {
                auto decodedCmd = decodeClientInteractObjectCommand(frame.payload());
                require(std::holds_alternative<ClientInteractObjectCommand>(decodedCmd));
                const auto& cmd = std::get<ClientInteractObjectCommand>(decodedCmd);
                require(cmd.objectId == *InteractiveObjectId::fromValue(101));
                require(cmd.targetCell == CellId::interior(value<CellSpaceId>(7)));
                require(cmd.interactionOrigin == Position3(100, 200, 300));
                require(cmd.expectedRevision == *ObjectRevision::fromValue(1));
                require(cmd.kind == ObjectInteractionKind::Activate);
                foundInteractCommand = true;
            }
        }
    }
    require(foundInteractCommand);

    objDisconnect.resyncPending = true;
    objCoordinator->frame(0.01f);
    require(objDisconnect.resyncCompletions == 0);
    objTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial(), true, 2, 2)),
        TransportChannel::ReliableOrdered);
    objTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial(), true, 2, 2)), TransportChannel::LatestWins);
    objCoordinator->frame(0.01f);
    require(objDisconnect.resyncCompletions == 0);
    require(objPresentation.calls == 2);
    require(objPresentation.interactiveObjects == 1);
    objTransportObserver->enqueue(MessageClass::ReliableOperation,
        MessageKind::ReliableInteractiveObjectInterestBaseline,
        encodeReliableInteractiveObjectInterestBaseline(interactiveObjectBaseline(SessionGeneration::initial(), 2, 2)),
        TransportChannel::ReliableOrdered);
    objCoordinator->frame(0.01f);
    require(objDisconnect.resyncCompletions == 1 && objPresentation.interactiveObjects == 2);
    require(
        objPresentation.observedObjectRevision(*InteractiveObjectId::fromValue(101)) == *ObjectRevision::fromValue(2));

    // Verify revision gating: object baseline with revision > snapshot revision is not applied to presentation
    objTransportObserver->enqueue(MessageClass::ReliableOperation,
        MessageKind::ReliableInteractiveObjectInterestBaseline,
        encodeReliableInteractiveObjectInterestBaseline(interactiveObjectBaseline(SessionGeneration::initial(), 3, 5)),
        TransportChannel::ReliableOrdered);
    objCoordinator->frame(0.01f);
    require(objPresentation.interactiveObjects == 2);

    // A newer baseline may not regress an individual object's revision.
    objTransportObserver->enqueue(MessageClass::ReliableOperation,
        MessageKind::ReliableInteractiveObjectInterestBaseline,
        encodeReliableInteractiveObjectInterestBaseline(
            interactiveObjectBaseline(SessionGeneration::initial(), 4, 6, 4)),
        TransportChannel::ReliableOrdered);
    objCoordinator->frame(0.01f);
    require(objStatus.last == ConnectionStatus::Reconnecting && objPresentation.interactiveObjects == 2);
    require(objInput.clearCalls == 1);

    // Inventory views apply only after the complete private/container/ground/equipment set, then UI proposals
    // leave as one authenticated transaction command.
    Input inventoryInput;
    Presentation inventoryPresentation;
    Status inventoryStatus;
    DisconnectOnce inventoryControl;
    inventoryControl.pending = false;
    auto inventoryTransport = std::make_unique<IdleTransport>();
    auto* inventoryTransportObserver = inventoryTransport.get();
    inventoryTransportObserver->acceptConnections = true;
    auto inventoryClock = std::make_unique<Clock>();
    auto inventoryCreated = ClientSessionRuntime::create(
        *inventoryTransport, *inventoryClock, timeouts, SessionGeneration::initial(), outbound);
    auto inventoryRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(inventoryCreated));
    auto inventoryVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 2));
    const std::array inventoryCapabilities{ inventoryReplicationCapability() };
    auto inventoryOffer
        = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(inventoryVersions), inventoryCapabilities, {}));
    auto inventoryPassword = AuthenticationMaterial::create(passwordBytes);
    require(inventoryPassword
        && inventoryRuntime->start(endpoint, ClientHello::fromOffer(std::move(inventoryOffer)),
               AuthenticationRequest::join(std::move(*inventoryPassword)))
            == HeadlessClientResult::Accepted);
    auto inventoryCoordinator
        = makeCoordinator(std::move(inventoryTransport), std::move(inventoryClock), std::move(inventoryRuntime),
            reconnect, inventoryInput, inventoryPresentation, inventoryStatus, &inventoryControl);
    inventoryCoordinator->frame(0.01f);
    inventoryTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
        encodeServerHello(serverHello(false, false, false, true)), TransportChannel::ReliableOrdered);
    inventoryCoordinator->frame(0.01f);
    auto inventoryAccepted = accepted(std::byte{ 7 });
    inventoryTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(inventoryAccepted), TransportChannel::ReliableOrdered);
    inventoryTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial(), true)),
        TransportChannel::ReliableOrdered);
    inventoryTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial(), true)), TransportChannel::LatestWins);
    inventoryTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePlayerInventoryBaseline,
        encodeReliablePlayerInventoryBaseline(playerInventoryBaseline(SessionGeneration::initial(), 1, 1, 0, 2)),
        TransportChannel::ReliableOrdered);
    inventoryTransportObserver->enqueue(MessageClass::ReliableOperation,
        MessageKind::ReliableContainerInventoryBaseline,
        encodeReliableContainerInventoryBaseline(containerInventoryBaseline(SessionGeneration::initial(), 1, 1)),
        TransportChannel::ReliableOrdered);
    inventoryCoordinator->frame(0.01f);
    require(inventoryPresentation.inventories == 0);
    inventoryTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePlayerInventoryBaseline,
        encodeReliablePlayerInventoryBaseline(playerInventoryBaseline(SessionGeneration::initial(), 1, 1, 1, 2)),
        TransportChannel::ReliableOrdered);
    inventoryTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableGroundItemBaseline,
        encodeReliableGroundItemBaseline(groundItemBaseline(SessionGeneration::initial(), 1, 1)),
        TransportChannel::ReliableOrdered);
    inventoryTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsEquipmentSnapshot,
        encodeLatestWinsEquipmentSnapshot(equipmentSnapshot(SessionGeneration::initial(), 1, 1)),
        TransportChannel::LatestWins);
    inventoryCoordinator->frame(0.01f);
    require(inventoryPresentation.inventories == 1 && inventoryPresentation.lastContainerCount == 1
        && inventoryPresentation.lastGroundCount == 0 && inventoryPresentation.lastEquipmentCount == 1);

    inventoryInput.nextInventory = InventoryTransactionCapture{ .kind = InventoryTransactionKind::TakeFromContainer,
        .prototypeId = value<ItemPrototypeId>(20),
        .stackId = value<ItemStackId>(12),
        .count = 1,
        .expectedInventoryRevision = value<InventoryRevision>(1),
        .interactionOrigin = Position3(0, 0, 0),
        .containerId = value<ContainerId>(30),
        .expectedContainerRevision = value<ContainerRevision>(1) };
    const auto sentBeforeInventory = inventoryTransportObserver->sentFrames.size();
    inventoryCoordinator->frame(0.01f);
    bool foundInventoryCommand = false;
    for (std::size_t index = sentBeforeInventory; index < inventoryTransportObserver->sentFrames.size(); ++index)
    {
        auto decoded = decodeProtocolFrame(inventoryTransportObserver->sentFrames[index]);
        auto* commandFrame = std::get_if<DecodedFrame>(&decoded);
        if (!commandFrame || commandFrame->messageKind() != MessageKind::ClientInventoryTransactionCommand)
            continue;
        auto decodedCommand = decodeClientInventoryTransactionCommand(commandFrame->payload());
        auto* command = std::get_if<ClientInventoryTransactionCommand>(&decodedCommand);
        foundInventoryCommand = command && command->kind == InventoryTransactionKind::TakeFromContainer
            && command->containerId == value<ContainerId>(30) && command->stackId == value<ItemStackId>(12)
            && command->expectedInventoryRevision == value<InventoryRevision>(1)
            && command->expectedContainerRevision == value<ContainerRevision>(1);
    }
    require(foundInventoryCommand);

    inventoryControl.resyncPending = true;
    inventoryCoordinator->frame(0.01f);
    inventoryTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial(), true)),
        TransportChannel::ReliableOrdered);
    inventoryTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePlayerInventoryBaseline,
        encodeReliablePlayerInventoryBaseline(playerInventoryBaseline(SessionGeneration::initial(), 1, 1, 0, 2)),
        TransportChannel::ReliableOrdered);
    inventoryTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableGroundItemBaseline,
        encodeReliableGroundItemBaseline(groundItemBaseline(SessionGeneration::initial(), 1, 1)),
        TransportChannel::ReliableOrdered);
    inventoryTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsEquipmentSnapshot,
        encodeLatestWinsEquipmentSnapshot(equipmentSnapshot(SessionGeneration::initial(), 1, 1)),
        TransportChannel::LatestWins);
    inventoryCoordinator->frame(0.01f);
    require(inventoryControl.resyncCompletions == 0 && inventoryPresentation.inventories == 1);
    inventoryTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliablePlayerInventoryBaseline,
        encodeReliablePlayerInventoryBaseline(playerInventoryBaseline(SessionGeneration::initial(), 1, 1, 1, 2)),
        TransportChannel::ReliableOrdered);
    inventoryCoordinator->frame(0.01f);
    require(inventoryControl.resyncCompletions == 1 && inventoryPresentation.inventories == 2);

    Input combatInput;
    Presentation combatPresentation;
    Status combatStatus;
    auto combatTransport = std::make_unique<IdleTransport>();
    auto* combatTransportObserver = combatTransport.get();
    combatTransportObserver->acceptConnections = true;
    auto combatClock = std::make_unique<Clock>();
    auto combatCreated = ClientSessionRuntime::create(
        *combatTransport, *combatClock, timeouts, SessionGeneration::initial(), outbound);
    auto combatRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(combatCreated));
    auto combatVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 10, 10));
    const std::array combatCapabilities{ combatReplicationCapability(), authoritativeInstantMagicCapability(),
        authoritativeTimedAreaMagicCapability() };
    auto combatOffer
        = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(combatVersions), combatCapabilities, {}));
    auto combatPassword = AuthenticationMaterial::create(passwordBytes);
    require(combatPassword
        && combatRuntime->start(endpoint, ClientHello::fromOffer(std::move(combatOffer)),
               AuthenticationRequest::join(std::move(*combatPassword)))
            == HeadlessClientResult::Accepted);
    auto combatCoordinator = makeCoordinator(std::move(combatTransport), std::move(combatClock),
        std::move(combatRuntime), reconnect, combatInput, combatPresentation, combatStatus);
    combatCoordinator->frame(0.01f);
    combatTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
        encodeServerHello(serverHello(false, false, false, false, true, 10, false, false, false, false, true)),
        TransportChannel::ReliableOrdered);
    combatCoordinator->frame(0.01f);
    combatTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(accepted(std::byte{ 8 })), TransportChannel::ReliableOrdered);
    combatTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial())), TransportChannel::ReliableOrdered);
    combatTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial())), TransportChannel::LatestWins);
    combatTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsCombatSnapshot,
        encodeLatestWinsCombatSnapshot(combatSnapshot(SessionGeneration::initial(), 1, 1)),
        TransportChannel::LatestWins);
    combatCoordinator->frame(0.01f);
    require(combatPresentation.combats == 1 && combatPresentation.lastCombatFatigue == 80.f);
    combatInput.nextMelee = MeleeAttackCapture{ value<ActorId>(1), value<ServerTick>(1), CombatRevision::initial(),
        CombatRevision::initial(), MeleeAttackType::Chop, 0.75f };
    const auto sentBeforeCombat = combatTransportObserver->sentFrames.size();
    combatCoordinator->frame(0.01f);
    bool foundCombatCommand = false;
    for (std::size_t index = sentBeforeCombat; index < combatTransportObserver->sentFrames.size(); ++index)
    {
        auto decoded = decodeProtocolFrame(combatTransportObserver->sentFrames[index]);
        auto* commandFrame = std::get_if<DecodedFrame>(&decoded);
        if (!commandFrame || commandFrame->messageKind() != MessageKind::ClientMeleeAttackCommand)
            continue;
        auto decodedCommand = decodeClientMeleeAttackCommand(commandFrame->payload());
        auto* command = std::get_if<ClientMeleeAttackCommand>(&decodedCommand);
        foundCombatCommand = command && command->targetActorId == value<ActorId>(1)
            && command->expectedAttackerRevision == CombatRevision::initial()
            && command->attackType == MeleeAttackType::Chop && command->attackStrength == 0.75f;
    }
    require(foundCombatCommand);
    combatInput.nextMagic = MagicUseCapture{ MagicUseSourceKind::Spell, 22, MagicUseTargetKind::Actor, 1,
        value<ServerTick>(1), CombatRevision::initial(), CombatRevision::initial(), InventoryRevision::initial() };
    const auto sentBeforeMagic = combatTransportObserver->sentFrames.size();
    combatCoordinator->frame(0.01f);
    bool foundMagicCommand = false;
    for (std::size_t index = sentBeforeMagic; index < combatTransportObserver->sentFrames.size(); ++index)
    {
        auto decoded = decodeProtocolFrame(combatTransportObserver->sentFrames[index]);
        auto* commandFrame = std::get_if<DecodedFrame>(&decoded);
        if (!commandFrame || commandFrame->messageKind() != MessageKind::ClientMagicUseCommand)
            continue;
        auto decodedCommand = decodeClientMagicUseCommand(commandFrame->payload());
        auto* command = std::get_if<ClientMagicUseCommand>(&decodedCommand);
        foundMagicCommand = command && command->sourceKind == MagicUseSourceKind::Spell && command->sourceId == 22
            && command->targetKind == MagicUseTargetKind::Actor && command->targetId == 1
            && command->expectedCasterRevision == CombatRevision::initial();
    }
    require(foundMagicCommand);

    Input weatherInput;
    Presentation weatherPresentation;
    Status weatherStatus;
    auto weatherTransport = std::make_unique<IdleTransport>();
    auto* weatherTransportObserver = weatherTransport.get();
    weatherTransportObserver->acceptConnections = true;
    auto weatherClock = std::make_unique<Clock>();
    auto weatherCreated = ClientSessionRuntime::create(
        *weatherTransport, *weatherClock, timeouts, SessionGeneration::initial(), outbound);
    auto weatherRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(weatherCreated));
    auto weatherVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 7, 7));
    const std::array weatherCapabilities{ weatherReplicationCapability() };
    auto weatherOffer
        = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(weatherVersions), weatherCapabilities, {}));
    auto weatherPassword = AuthenticationMaterial::create(passwordBytes);
    require(weatherPassword
        && weatherRuntime->start(endpoint, ClientHello::fromOffer(std::move(weatherOffer)),
               AuthenticationRequest::join(std::move(*weatherPassword)))
            == HeadlessClientResult::Accepted);
    auto weatherCoordinator = makeCoordinator(std::move(weatherTransport), std::move(weatherClock),
        std::move(weatherRuntime), reconnect, weatherInput, weatherPresentation, weatherStatus);
    weatherCoordinator->frame(0.01f);
    weatherTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
        encodeServerHello(serverHello(false, false, false, false, false, 7, false, true)),
        TransportChannel::ReliableOrdered);
    weatherCoordinator->frame(0.01f);
    weatherTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(accepted(std::byte{ 14 })), TransportChannel::ReliableOrdered);
    weatherTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial())), TransportChannel::ReliableOrdered);
    weatherTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial())), TransportChannel::LatestWins);
    weatherCoordinator->frame(0.01f);
    require(weatherCoordinator->multiplayerState() != MultiplayerState::Ready && weatherPresentation.weathers == 0);
    const auto weatherBaseline = weatherState(SessionGeneration::initial(), 5, 1, 1, true);
    weatherTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableWeatherState,
        encodeReliableWeatherState(weatherBaseline), TransportChannel::ReliableOrdered);
    weatherCoordinator->frame(0.01f);
    require(weatherCoordinator->multiplayerState() == MultiplayerState::Ready && weatherPresentation.weathers == 1
        && weatherPresentation.lastWeatherTick == value<ServerTick>(5)
        && weatherPresentation.lastWeatherRegions.size() == 1
        && weatherPresentation.lastWeatherRegions[0].targetWeather == value<WeatherId>(2));
    weatherTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableWeatherState,
        encodeReliableWeatherState(weatherBaseline), TransportChannel::ReliableOrdered);
    weatherCoordinator->frame(0.01f);
    require(weatherPresentation.weathers == 1);
    weatherPresentation.weatherResult = ProviderResult::ContentMappingFailed;
    weatherTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableWeatherState,
        encodeReliableWeatherState(weatherState(SessionGeneration::initial(), 6, 2, 2, false, 3)),
        TransportChannel::ReliableOrdered);
    weatherCoordinator->frame(0.01f);
    require(weatherPresentation.weathers == 2 && weatherStatus.last == ConnectionStatus::ContentMappingFailed);

    Input timeInput;
    Presentation timePresentation;
    Status timeStatus;
    auto timeTransport = std::make_unique<IdleTransport>();
    auto* timeTransportObserver = timeTransport.get();
    timeTransportObserver->acceptConnections = true;
    auto timeClock = std::make_unique<Clock>();
    auto timeCreated
        = ClientSessionRuntime::create(*timeTransport, *timeClock, timeouts, SessionGeneration::initial(), outbound);
    auto timeRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(timeCreated));
    auto timeVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 8, 8));
    const std::array timeCapabilities{ combatReplicationCapability(), worldTimeReplicationCapability(),
        authoritativeWaitRestCapability() };
    auto timeOffer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(timeVersions), timeCapabilities, {}));
    auto timePassword = AuthenticationMaterial::create(passwordBytes);
    require(timePassword
        && timeRuntime->start(endpoint, ClientHello::fromOffer(std::move(timeOffer)),
               AuthenticationRequest::join(std::move(*timePassword)))
            == HeadlessClientResult::Accepted);
    auto timeCoordinator = makeCoordinator(std::move(timeTransport), std::move(timeClock), std::move(timeRuntime),
        reconnect, timeInput, timePresentation, timeStatus);
    timeCoordinator->frame(0.01f);
    timeTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
        encodeServerHello(serverHello(false, false, false, false, true, 8, false, false, true, true)),
        TransportChannel::ReliableOrdered);
    timeCoordinator->frame(0.01f);
    timeTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(accepted(std::byte{ 15 })), TransportChannel::ReliableOrdered);
    timeTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial())), TransportChannel::ReliableOrdered);
    timeTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial())), TransportChannel::LatestWins);
    timeTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsCombatSnapshot,
        encodeLatestWinsCombatSnapshot(combatSnapshot(SessionGeneration::initial(), 1, 1)),
        TransportChannel::LatestWins);
    timeCoordinator->frame(0.01f);
    require(timeCoordinator->multiplayerState() != MultiplayerState::Ready && timePresentation.worldTimes == 0);
    const auto timeBaseline = worldTimeState(SessionGeneration::initial(), 5, true);
    timeTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableWorldTimeState,
        encodeReliableWorldTimeState(timeBaseline), TransportChannel::ReliableOrdered);
    timeCoordinator->frame(0.01f);
    require(timeCoordinator->multiplayerState() == MultiplayerState::Ready && timePresentation.worldTimes == 1
        && timePresentation.lastWorldTime && timePresentation.lastWorldTime->time.day == 30
        && timePresentation.lastWorldTime->time.month == 1);
    timeTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableWorldTimeState,
        encodeReliableWorldTimeState(timeBaseline), TransportChannel::ReliableOrdered);
    timeCoordinator->frame(0.01f);
    require(timePresentation.worldTimes == 1);
    const auto sentBeforeWait = timeTransportObserver->sentFrames.size();
    timeCoordinator->setGameRunning(true);
    require(timeCoordinator->submitWaitRest(2, WaitRestMode::Rest));
    timeCoordinator->frame(0.01f);
    bool sentWaitRest = false;
    for (std::size_t index = sentBeforeWait; index < timeTransportObserver->sentFrames.size(); ++index)
    {
        const auto frame = decodeProtocolFrame(timeTransportObserver->sentFrames[index]);
        const auto* decoded = std::get_if<DecodedFrame>(&frame);
        if (!decoded || decoded->messageKind() != MessageKind::ReliableOperation)
            continue;
        const auto operation = decodeReliableOperation(decoded->payload());
        const auto* value = std::get_if<ReliableOperation>(&operation);
        const auto* request = value ? std::get_if<WaitRestRequest>(&value->body()) : nullptr;
        sentWaitRest = request && request->hours() == 2 && request->mode() == WaitRestMode::Rest;
    }
    require(sentWaitRest && !timeCoordinator->submitWaitRest(0, WaitRestMode::Rest));

    Input dialogueInput;
    Presentation dialoguePresentation;
    Status dialogueStatus;
    DisconnectOnce dialogueDisconnect;
    dialogueDisconnect.pending = false;
    auto dialogueTransport = std::make_unique<IdleTransport>();
    auto* dialogueTransportObserver = dialogueTransport.get();
    dialogueTransportObserver->acceptConnections = true;
    auto dialogueClock = std::make_unique<Clock>();
    auto dialogueCreated = ClientSessionRuntime::create(
        *dialogueTransport, *dialogueClock, timeouts, SessionGeneration::initial(), outbound);
    auto dialogueRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(dialogueCreated));
    auto dialogueVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 6, 6));
    const std::array dialogueCapabilities{ dialogueChoiceCapability() };
    auto dialogueOffer = std::get<CapabilityOffer>(
        CapabilityOffer::create(std::move(dialogueVersions), dialogueCapabilities, {}, testContentManifestId()));
    const std::array dialoguePasswordBytes{ std::byte{ 12 } };
    auto dialoguePassword = AuthenticationMaterial::create(dialoguePasswordBytes);
    require(dialoguePassword
        && dialogueRuntime->start(endpoint, ClientHello::fromOffer(std::move(dialogueOffer)),
               AuthenticationRequest::join(std::move(*dialoguePassword)))
            == HeadlessClientResult::Accepted);
    auto dialogueCoordinator
        = makeCoordinator(std::move(dialogueTransport), std::move(dialogueClock), std::move(dialogueRuntime), reconnect,
            dialogueInput, dialoguePresentation, dialogueStatus, &dialogueDisconnect);
    dialogueCoordinator->frame(0.01f);
    const auto dialogueHello = encodeServerHello(serverHello(false, false, false, false, false, 6, true));
    dialogueTransportObserver->enqueue(
        MessageClass::SessionControl, MessageKind::ServerHello, dialogueHello, TransportChannel::ReliableOrdered);
    dialogueCoordinator->frame(0.01f);
    dialogueTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(accepted(std::byte{ 12 }, 2 * MinimumResumeTokenLifetimeMilliseconds)),
        TransportChannel::ReliableOrdered);
    dialogueTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial())), TransportChannel::ReliableOrdered);
    dialogueTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial())), TransportChannel::LatestWins);
    dialogueCoordinator->frame(0.01f);
    require(dialogueCoordinator->multiplayerState() == MultiplayerState::Ready);
    require(dialogueCoordinator->submitDialogueChoice(8) == DialogueChoiceSubmissionResult::Unmapped);
    require(dialogueCoordinator->submitDialogueChoice(7) == DialogueChoiceSubmissionResult::Pending);
    require(dialogueCoordinator->submitDialogueChoice(7) == DialogueChoiceSubmissionResult::Unavailable);
    require(!dialogueCoordinator->takeDialogueChoiceResolution());
    dialogueCoordinator->frame(0.01f);

    std::vector<ClientDialogueChoiceCommand> sentDialogueChoices;
    const auto collectDialogueChoices = [&] {
        sentDialogueChoices.clear();
        for (const auto& bytes : dialogueTransportObserver->sentFrames)
        {
            const auto decoded = decodeProtocolFrame(bytes);
            const auto* decodedFrame = std::get_if<DecodedFrame>(&decoded);
            if (!decodedFrame || decodedFrame->messageKind() != MessageKind::ClientDialogueChoiceCommand)
                continue;
            const auto command = decodeClientDialogueChoiceCommand(decodedFrame->payload());
            if (const auto* value = std::get_if<ClientDialogueChoiceCommand>(&command))
                sentDialogueChoices.push_back(*value);
        }
    };
    collectDialogueChoices();
    require(sentDialogueChoices.size() == 1 && sentDialogueChoices.front().choiceId == value<DialogueChoiceId>(40));
    const auto retainedDialogueCommandId = sentDialogueChoices.front().commandId;

    dialogueDisconnect.pending = true;
    dialogueCoordinator->frame(0.01f);
    require(dialogueStatus.last == ConnectionStatus::Reconnecting);
    dialogueCoordinator->frame(0.01f);
    dialogueTransportObserver->enqueue(
        MessageClass::SessionControl, MessageKind::ServerHello, dialogueHello, TransportChannel::ReliableOrdered);
    dialogueCoordinator->frame(0.01f);
    const auto resumedGeneration = *SessionGeneration::initial().next();
    dialogueTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(accepted(std::byte{ 13 })), TransportChannel::ReliableOrdered);
    dialogueTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(resumedGeneration)), TransportChannel::ReliableOrdered);
    dialogueTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(resumedGeneration)), TransportChannel::LatestWins);
    dialogueCoordinator->frame(0.01f);
    dialogueCoordinator->frame(0.01f);
    collectDialogueChoices();
    require(sentDialogueChoices.size() == 2 && sentDialogueChoices.back().commandId == retainedDialogueCommandId
        && sentDialogueChoices.back().choiceId == value<DialogueChoiceId>(40)
        && dialogueStatus.last == ConnectionStatus::Resumed);
    const auto& retriedDialogue = sentDialogueChoices.back();
    dialogueTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableDialogueChoiceResult,
        encodeReliableDialogueChoiceResult(
            { value<SessionId>(1), resumedGeneration, retriedDialogue.commandSequence, retainedDialogueCommandId,
                value<DialogueChoiceId>(40), DialogueChoiceDisposition::Committed, true, value<CanonicalRevision>(2) }),
        TransportChannel::ReliableOrdered);
    dialogueCoordinator->frame(0.01f);
    const auto dialogueResolution = dialogueCoordinator->takeDialogueChoiceResolution();
    require(dialogueResolution && dialogueResolution->localChoice == 7 && dialogueResolution->committed()
        && dialogueResolution->duplicate && !dialogueCoordinator->takeDialogueChoiceResolution());

    Input deferredInput;
    Presentation deferredPresentation;
    Status deferredStatus;
    auto deferredTransport = std::make_unique<IdleTransport>();
    auto* deferredTransportObserver = deferredTransport.get();
    deferredTransportObserver->acceptConnections = true;
    auto deferredClock = std::make_unique<Clock>();
    auto deferredCreated = ClientSessionRuntime::create(
        *deferredTransport, *deferredClock, timeouts, SessionGeneration::initial(), outbound);
    auto deferredRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(deferredCreated));
    auto deferredVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 2, 2));
    auto deferredOffer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(deferredVersions), {}, {}));
    auto deferredPassword = AuthenticationMaterial::create(passwordBytes);
    require(deferredPassword
        && deferredRuntime->start(endpoint, ClientHello::fromOffer(std::move(deferredOffer)),
               AuthenticationRequest::join(std::move(*deferredPassword)))
            == HeadlessClientResult::Accepted);
    auto deferredCoordinator = makeCoordinator(std::move(deferredTransport), std::move(deferredClock),
        std::move(deferredRuntime), reconnect, deferredInput, deferredPresentation, deferredStatus);
    deferredCoordinator->setGameRunning(false);
    deferredCoordinator->frame(0.01f);
    deferredTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
        encodeServerHello(serverHello()), TransportChannel::ReliableOrdered);
    deferredCoordinator->frame(0.01f);
    deferredTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(accepted(std::byte{ 9 })), TransportChannel::ReliableOrdered);
    deferredTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial())), TransportChannel::ReliableOrdered);
    deferredTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial())), TransportChannel::LatestWins);
    deferredCoordinator->frame(0.01f);
    require(deferredCoordinator->multiplayerState() == MultiplayerState::Ready
        && deferredCoordinator->gameStartRequested() && deferredPresentation.calls == 0
        && deferredPresentation.advances == 0 && deferredInput.calls == 0);
    deferredCoordinator->setGameRunning(true);
    deferredCoordinator->frame(0.01f);
    require(!deferredCoordinator->gameStartRequested() && deferredPresentation.calls == 1
        && deferredPresentation.advances == 1 && deferredInput.calls == 1);

    Input chargenInput;
    Presentation chargenPresentation;
    Status chargenStatus;
    auto chargenTransport = std::make_unique<IdleTransport>();
    auto* chargenTransportObserver = chargenTransport.get();
    chargenTransportObserver->acceptConnections = true;
    auto chargenClock = std::make_unique<Clock>();
    auto* chargenClockObserver = chargenClock.get();
    auto chargenCreated = ClientSessionRuntime::create(
        *chargenTransport, *chargenClock, timeouts, SessionGeneration::initial(), outbound);
    auto chargenRuntime = std::get<std::unique_ptr<ClientSessionRuntime>>(std::move(chargenCreated));
    auto chargenVersions = std::get<ProtocolVersionRange>(ProtocolVersionRange::create(1, 3, 3));
    auto chargenOffer = std::get<CapabilityOffer>(CapabilityOffer::create(std::move(chargenVersions), {}, {}));
    auto chargenPassword = AuthenticationMaterial::create(passwordBytes);
    require(chargenPassword
        && chargenRuntime->start(endpoint, ClientHello::fromOffer(std::move(chargenOffer)),
               AuthenticationRequest::join(std::move(*chargenPassword)))
            == HeadlessClientResult::Accepted);
    auto chargenCoordinator = makeCoordinator(std::move(chargenTransport), std::move(chargenClock),
        std::move(chargenRuntime), reconnect, chargenInput, chargenPresentation, chargenStatus);
    chargenCoordinator->frame(0.01f);
    chargenTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::ServerHello,
        encodeServerHello(serverHello(false, false, false, false, false, 3)), TransportChannel::ReliableOrdered);
    chargenCoordinator->frame(0.01f);
    chargenTransportObserver->enqueue(MessageClass::SessionControl, MessageKind::AuthenticationAccepted,
        encodeAuthenticationAccepted(
            accepted(std::byte{ 10 }, MinimumResumeTokenLifetimeMilliseconds, false, CharacterLifecycle::NewCharacter)),
        TransportChannel::ReliableOrdered);
    chargenTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableInterestBaseline,
        encodeReliableInterestBaseline(selfBaseline(SessionGeneration::initial(), true)),
        TransportChannel::ReliableOrdered);
    chargenTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial(), true)), TransportChannel::LatestWins);
    chargenCoordinator->frame(0.01f);
    for (std::uint64_t sequence = 1; sequence <= MaximumRetainedLocomotionInputs + 1; ++sequence)
    {
        chargenClockObserver->nanoseconds = sequence * 250'000'000;
        chargenTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
            encodeLatestWinsSnapshot(
                selfSnapshot(SessionGeneration::initial(), true, sequence + 1, sequence + 1, sequence)),
            TransportChannel::LatestWins);
        chargenCoordinator->frame(0.01f);
    }
    require(chargenCoordinator->multiplayerState() == MultiplayerState::Ready);
    require(chargenCoordinator->characterLifecycle() == CharacterLifecycle::NewCharacter);
    require(chargenPresentation.calls == 0);
    require(chargenInput.calls == 0);
    require(chargenCoordinator->submitCharacterCreation(CompleteCharacterCreation{}));
    const auto safePointRevision = MaximumRetainedLocomotionInputs + 3;
    chargenTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(
            SessionGeneration::initial(), true, safePointRevision, safePointRevision, safePointRevision - 1)),
        TransportChannel::LatestWins);
    chargenCoordinator->frame(0.01f);
    require(chargenCoordinator->characterLifecycle() == CharacterLifecycle::NewCharacter
        && chargenPresentation.calls == 0 && chargenInput.calls == 0);
    chargenTransportObserver->enqueue(MessageClass::ReliableOperation, MessageKind::ReliableCharacterProfile,
        encodeReliableCharacterProfile({ value<SessionId>(1), SessionGeneration::initial(), value<PlayerId>(1),
            CharacterConfirmationResult::Confirmed, establishedCharacterProfile() }),
        TransportChannel::ReliableOrdered);
    chargenCoordinator->frame(0.01f);
    require(chargenCoordinator->characterLifecycle() == CharacterLifecycle::EstablishedCharacter
        && chargenPresentation.calls == 1 && chargenPresentation.lastObservedPlayers == 2 && chargenInput.calls == 1);

    const auto transientStartupCell = CellId::exterior(value<CellSpaceId>(4), 0, 0);
    chargenInput.nextTransition
        = CellTransitionCapture{ ProviderResult::Accepted, CellTransition(transientStartupCell) };
    chargenPresentation.lastAllowLocalCellCorrection = false;
    const auto sentBeforeTransientTransition = chargenTransportObserver->sentFrames.size();
    chargenCoordinator->frame(0.01f);
    std::optional<CommandSequence> transientTransitionSequence;
    for (std::size_t index = sentBeforeTransientTransition; index < chargenTransportObserver->sentFrames.size();
        ++index)
    {
        auto decoded = decodeProtocolFrame(chargenTransportObserver->sentFrames[index]);
        const auto* commandFrame = std::get_if<DecodedFrame>(&decoded);
        if (!commandFrame || commandFrame->messageKind() != MessageKind::ReliableOperation)
            continue;
        auto operation = decodeReliableOperation(commandFrame->payload());
        const auto* reliable = std::get_if<ReliableOperation>(&operation);
        const auto* transition = reliable ? std::get_if<CellTransition>(&reliable->body()) : nullptr;
        if (transition && transition->requestedCell() == transientStartupCell)
            transientTransitionSequence = reliable->header().commandHeader().commandSequence();
    }
    require(transientTransitionSequence && chargenCoordinator->multiplayerState() == MultiplayerState::Ready
        && !chargenPresentation.lastAllowLocalCellCorrection);

    chargenTransportObserver->enqueue(MessageClass::LatestWinsSnapshot, MessageKind::LatestWinsSnapshot,
        encodeLatestWinsSnapshot(selfSnapshot(SessionGeneration::initial(), true, safePointRevision + 1,
            safePointRevision + 1, transientTransitionSequence->value())),
        TransportChannel::LatestWins);
    chargenCoordinator->frame(0.01f);
    require(chargenCoordinator->multiplayerState() == MultiplayerState::Ready
        && chargenPresentation.lastAllowLocalCellCorrection);

    require(
        std::get<TES3MP::OpenMWAdapter::ClientCompositionFailure>(TES3MP::OpenMWAdapter::makeClientCoordinator("", 0, 0,
            "unreachable/credential", {}, TES3MP::testContentManifestId(), TES3MP::OpenMWAdapter::ClientProviders{}))
        == TES3MP::OpenMWAdapter::ClientCompositionFailure::ProvidersUnavailable);
    const TES3MP::OpenMWAdapter::ClientProviders providers{ &input, &presentation, &status, nullptr };
    require(std::get<TES3MP::OpenMWAdapter::ClientCompositionFailure>(TES3MP::OpenMWAdapter::makeClientCoordinator(
                "", 25560, 1000, {}, {}, TES3MP::testContentManifestId(), providers))
        == TES3MP::OpenMWAdapter::ClientCompositionFailure::InvalidEndpoint);
    require(std::get<TES3MP::OpenMWAdapter::ClientCompositionFailure>(TES3MP::OpenMWAdapter::makeClientCoordinator(
                "127.0.0.1", 25560, 0, {}, {}, TES3MP::testContentManifestId(), providers))
        == TES3MP::OpenMWAdapter::ClientCompositionFailure::InvalidTimeout);

    const auto hostOnly = TES3MP::OpenMWAdapter::parseServerAddress("example.org", 25565);
    require(hostOnly && hostOnly->host() == "example.org" && hostOnly->port() == 25565);
    const auto uri = TES3MP::OpenMWAdapter::parseServerAddress("tes3mp://127.0.0.1:25570", 25565);
    require(uri && uri->host() == "127.0.0.1" && uri->port() == 25570);
    require(TES3MP::OpenMWAdapter::parseServerAddress("TES3MP://example.org", 25565));
    const auto ipv6 = TES3MP::OpenMWAdapter::parseServerAddress("tes3mp://[::1]:25571", 25565);
    require(ipv6 && ipv6->host() == "::1" && ipv6->port() == 25571);
    require(!TES3MP::OpenMWAdapter::parseServerAddress("http://example.org", 25565));
    require(!TES3MP::OpenMWAdapter::parseServerAddress("tes3mp://example.org/path", 25565));
    require(!TES3MP::OpenMWAdapter::parseServerAddress("::1", 25565));
    require(!TES3MP::OpenMWAdapter::parseServerAddress("example.org:0", 25565));

    // PlayerProfileManager and credential hashing tests
    {
        using namespace TES3MP::OpenMWAdapter;
        require(PlayerProfileManager::isValidUsername("Jiub"));
        require(PlayerProfileManager::isValidUsername("Player_1"));
        require(!PlayerProfileManager::isValidUsername("ab"));
        require(!PlayerProfileManager::isValidUsername("user with spaces"));
        require(!PlayerProfileManager::isValidUsername("invalid!char"));

        const auto hash1 = computeCredentialHash("Jiub", "mypassword");
        const auto hash2 = computeCredentialHash("jiub", "mypassword");
        require(hash1 == hash2);
        const auto hash3 = computeCredentialHash("Jiub", "wrongpassword");
        require(hash1 != hash3);
        const auto endpointHash1 = deriveEndpointCredential(hash1, "example.org", 25565);
        const auto endpointHash2 = deriveEndpointCredential(hash1, "EXAMPLE.ORG", 25565);
        require(endpointHash1 == endpointHash2);
        require(endpointHash1 != deriveEndpointCredential(hash1, "example.org", 25566));
        require(endpointHash1 != deriveEndpointCredential(hash1, "other.example", 25565));

        const auto tempProfileFile = std::filesystem::temp_directory_path() / "tes3mp_test_profiles.json";
        std::filesystem::remove(tempProfileFile);

        PlayerProfileManager manager;
        require(!manager.load(tempProfileFile));
        require(!manager.hasProfiles());

        require(manager.addProfile("Jiub", "pass1"));
        require(manager.hasProfiles());
        require(manager.activeUsername() == "Jiub");
        require(manager.addProfile("Fargoth", "pass2"));
        require(manager.profiles().size() == 2);
        require(manager.setActive("Fargoth"));
        require(manager.activeUsername() == "Fargoth");
        require(manager.save(tempProfileFile));
        {
            std::ifstream saved(tempProfileFile);
            const std::string text((std::istreambuf_iterator<char>(saved)), std::istreambuf_iterator<char>());
            require(text.find("\"password\"") == std::string::npos);
            require(text.find("\"credential\"") != std::string::npos);
            require(text.find("pass1") == std::string::npos && text.find("pass2") == std::string::npos);
        }

        PlayerProfileManager loaded;
        require(loaded.load(tempProfileFile));
        require(loaded.profiles().size() == 2);
        require(loaded.activeUsername() == "Fargoth");
        const auto* loadedJiub = loaded.getProfile("Jiub");
        require(loadedJiub && loadedJiub->credential == computeCredentialHash("Jiub", "pass1"));
        const auto* loadedFargoth = loaded.getProfile("Fargoth");
        require(loadedFargoth && loadedFargoth->credential == computeCredentialHash("Fargoth", "pass2"));

        require(loaded.deleteProfile("Jiub"));
        require(loaded.profiles().size() == 1);
        require(loaded.getProfile("Jiub") == nullptr);

        std::filesystem::remove(tempProfileFile);
        {
            std::ofstream legacy(tempProfileFile);
            legacy << "{\n  \"active\": \"Jiub\",\n  \"profiles\": [\n"
                      "    { \"username\": \"Jiub\", \"password\": \"oldpass\" }\n  ]\n}\n";
        }
        PlayerProfileManager migrated;
        require(migrated.load(tempProfileFile));
        require(migrated.getProfile("Jiub")
            && migrated.getProfile("Jiub")->credential == computeCredentialHash("Jiub", "oldpass"));
        require(migrated.save(tempProfileFile));
        {
            std::ifstream saved(tempProfileFile);
            const std::string text((std::istreambuf_iterator<char>(saved)), std::istreambuf_iterator<char>());
            require(text.find("oldpass") == std::string::npos && text.find("\"password\"") == std::string::npos);
        }
        std::filesystem::remove(tempProfileFile);
    }

#ifdef TES3MP_ADAPTER_TEST_HAS_GNS
    auto launcher = TES3MP::OpenMWAdapter::makeClientLauncher({ 25565, 1'000, {},
        std::filesystem::temp_directory_path(), {}, {}, TES3MP::testContentManifestId(), providers });
    require(static_cast<bool>(launcher));
    const auto profileCredential = TES3MP::OpenMWAdapter::computeCredentialHash("Jiub", "testpass");
    launcher->setPlayerProfile("Jiub", profileCredential);
    require(launcher->activePlayerUsername() == "Jiub");
    launcher->setJoinPassword("retry-test");
    require(launcher->connect("127.0.0.1:9"));
    launcher->confirmGameStart(false);
    require(launcher->multiplayerState() == TES3MP::OpenMWAdapter::MultiplayerState::Failed);
    require(launcher->connect("127.0.0.1:9"));
    require(launcher->failure().empty());
    launcher->confirmGameStart(false);
#endif
}
