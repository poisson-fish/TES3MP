#include "canonical_persistence_file.hpp"
#include "connection_session_coordinator.hpp"
#include "native/inventory_host.hpp"
#include "player_identity_file.hpp"
#include "queue_telemetry.hpp"
#include "server_application.hpp"
#include "server_config.hpp"
#include "server_protocol_profile.hpp"
#include "world_content.hpp"

#include <tes3mp/canonical_persistence.hpp>
#include <tes3mp/observability.hpp>
#include <tes3mp/server_authentication.hpp>
#include <tes3mp/transport_gns.hpp>

#include <algorithm>
#include <csignal>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace
{
    volatile std::sig_atomic_t stopRequested = 0;
    void requestStop(int)
    {
        stopRequested = 1;
    }

#ifdef _WIN32
    class HighResSleeper
    {
    public:
        HighResSleeper() noexcept
        {
#ifdef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
            mTimer = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
#endif
            if (!mTimer)
                mTimer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
        }
        ~HighResSleeper() noexcept
        {
            if (mTimer)
                CloseHandle(mTimer);
        }
        HighResSleeper(const HighResSleeper&) = delete;
        HighResSleeper& operator=(const HighResSleeper&) = delete;

        void sleepUntil(std::chrono::steady_clock::time_point deadline) const noexcept
        {
            const auto now = std::chrono::steady_clock::now();
            if (deadline <= now)
                return;
            if (!mTimer)
            {
                std::this_thread::sleep_until(deadline);
                return;
            }
            const auto remaining100ns
                = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count() / 100;
            if (remaining100ns <= 0)
                return;
            LARGE_INTEGER due{};
            due.QuadPart = -remaining100ns;
            if (SetWaitableTimer(mTimer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(mTimer, INFINITE);
            else
                std::this_thread::sleep_until(deadline);
        }

    private:
        HANDLE mTimer = nullptr;
    };
#else
    class HighResSleeper
    {
    public:
        void sleepUntil(std::chrono::steady_clock::time_point deadline) const noexcept
        {
            std::this_thread::sleep_until(deadline);
        }
    };
#endif

    class SteadyMonotonicClock final : public TES3MP::MonotonicClock
    {
    public:
        TES3MP::MonotonicInstant now() const noexcept override
        {
            const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
            const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
            return TES3MP::MonotonicInstant::fromNanoseconds(static_cast<std::uint64_t>(nanoseconds));
        }
    };
}

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        std::cerr << "usage: tes3mp_server <config-file>\n";
        return 2;
    }
    std::ifstream configStream(argv[1], std::ios::binary);
    if (!configStream)
    {
        std::cerr << "configuration unavailable\n";
        return 2;
    }
    std::string text;
    text.reserve(TES3MP::ServerApp::MaximumConfigBytes + 1);
    char byte = 0;
    while (configStream.get(byte) && text.size() <= TES3MP::ServerApp::MaximumConfigBytes)
        text.push_back(byte);
    auto parsed = TES3MP::ServerApp::parseServerConfig(text);
    if (const auto* error = std::get_if<TES3MP::ServerApp::ConfigError>(&parsed))
    {
        std::cerr << TES3MP::ServerApp::describeConfigError(*error) << '\n';
        return 2;
    }
    auto config = std::get<TES3MP::ServerApp::ServerConfig>(std::move(parsed));
    const auto configDirectory = std::filesystem::absolute(std::filesystem::path(argv[1])).parent_path();
    const auto resolve = [&](std::filesystem::path& path) {
        if (!path.empty() && path.is_relative())
            path = configDirectory / path;
    };
    resolve(config.joinPasswordFile);
    resolve(config.playerIdentityFile);
    resolve(config.nativeInventoryFile);

    auto worldContent = TES3MP::ServerApp::nativeWorldContent(config.contentManifest);

    auto password = TES3MP::ServerApp::loadJoinPassword(config.joinPasswordFile);
    if (const auto* error = std::get_if<TES3MP::ServerApp::ConfigError>(&password))
    {
        std::cerr << TES3MP::ServerApp::describeConfigError(*error) << '\n';
        return 2;
    }

    const auto connectionCapacity = std::min(config.maxConnections, TES3MP::TransportLimits::MaxConnections);
    const auto pendingCapacity = std::min<std::size_t>(
        TES3MP::TransportLimits::MaxPendingAttempts, std::max<std::size_t>(8, connectionCapacity));
    auto limits = TES3MP::TransportLimits::create(
        1, pendingCapacity, connectionCapacity, TES3MP::TransportLimits::MaxRetainedEvents);
    if (!limits)
    {
        std::cerr << "invalid compiled transport limits\n";
        return 3;
    }
    TES3MP::ServerApp::QueueDrainTelemetry queueTelemetry;
    auto factory = TES3MP::makeGameNetworkingSocketsTransport(*limits, queueTelemetry);
    if (!factory)
    {
        std::cerr << "transport initialization failed\n";
        return 3;
    }
    if (!TES3MP::ServerApp::disconnectGraceAccepted(config.disconnectGraceMilliseconds))
    {
        std::cerr << "disconnect grace is outside protocol bounds\n";
        return 2;
    }

    SteadyMonotonicClock clock;
    auto crypto = TES3MP::makeProductionCredentialCrypto();
    TES3MP::CredentialDigest configurationDigest;
    const auto configurationBytes
        = std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()), text.size());
    const auto configurationId = crypto && crypto->sha256(configurationBytes, configurationDigest)
        ? TES3MP::ServerConfigurationId::fromBytes(configurationDigest.bytes)
        : std::nullopt;
    if (!configurationId)
    {
        std::cerr << "configuration identity is unavailable\n";
        return 2;
    }
    auto ratePolicy = TES3MP::AuthenticationRateLimitPolicy::create(TES3MP::ServerApp::SourceAuthenticationBurst,
        TES3MP::ServerApp::GlobalAuthenticationBurst, TES3MP::ServerApp::AuthenticationRefillMilliseconds,
        TES3MP::ServerApp::AuthenticationRefillMilliseconds);
    auto limiter = ratePolicy ? TES3MP::AuthenticationRateLimiter::create(*ratePolicy, clock.now()) : nullptr;
    auto joinProvider = crypto ? TES3MP::JoinPasswordAuthenticationProvider::create(
                                     *crypto, std::get<TES3MP::AuthenticationMaterial>(std::move(password)))
                               : nullptr;
    auto resumeStore = crypto ? TES3MP::ResumeTokenStore::create(*crypto, config.disconnectGraceMilliseconds) : nullptr;

    auto identityFileResult = TES3MP::ServerApp::PlayerIdentityFile::open(config.playerIdentityFile);
    if (const auto* identityError = std::get_if<TES3MP::ServerApp::PlayerIdentityFileError>(&identityFileResult))
    {
        if (*identityError == TES3MP::ServerApp::PlayerIdentityFileError::UnsupportedVersion)
            std::cerr << "player identity file version is unsupported; V5 is required\n";
        else
            std::cerr << "player identity file could not be loaded\n";
        return 2;
    }
    auto identityFile = std::move(std::get<std::unique_ptr<TES3MP::ServerApp::PlayerIdentityFile>>(identityFileResult));
    for (const auto& record : identityFile->records())
        if (record.savedPlayer && !config.contentManifest.contains(record.savedPlayer->transform().cell()))
        {
            std::cerr << "persisted player state validation failed\n";
            return 2;
        }

    std::vector<TES3MP::PersistenceSeed> persistenceSeeds{ { 2, worldContent.weatherRandomState.words() } };
    auto persistenceIdentity
        = TES3MP::CanonicalPersistenceIdentity::create(config.contentManifest.id(), *configurationId, persistenceSeeds);
    auto persistencePath = config.playerIdentityFile;
    persistencePath += ".world-v2";
    auto persistenceFileResult = persistenceIdentity
        ? TES3MP::ServerApp::CanonicalPersistenceFile::open(persistencePath, *persistenceIdentity)
        : std::variant<std::unique_ptr<TES3MP::ServerApp::CanonicalPersistenceFile>,
              TES3MP::ServerApp::CanonicalPersistenceFileError>(
              TES3MP::ServerApp::CanonicalPersistenceFileError::Malformed);
    if (const auto* persistenceError
        = std::get_if<TES3MP::ServerApp::CanonicalPersistenceFileError>(&persistenceFileResult))
    {
        if (*persistenceError == TES3MP::ServerApp::CanonicalPersistenceFileError::IdentityMismatch)
            std::cerr << "canonical persistence content, configuration, or seed identity mismatch\n";
        else if (*persistenceError == TES3MP::ServerApp::CanonicalPersistenceFileError::UnsupportedVersion)
            std::cerr << "unsupported canonical save version; select a new campaign explicitly\n";
        else
            std::cerr << "canonical persistence file could not be verified\n";
        return 2;
    }
    auto persistenceFile
        = std::move(std::get<std::unique_ptr<TES3MP::ServerApp::CanonicalPersistenceFile>>(persistenceFileResult));
    persistenceFile->setFlushIntervalMilliseconds(config.saveIntervalMilliseconds);

    auto restoredState = persistenceFile->restoredState();
    if (restoredState)
        for (const auto& player : restoredState->players())
            if (!config.contentManifest.contains(player.transform().cell()))
            {
                std::cerr << "persisted canonical player validation failed\n";
                return 2;
            }

    std::vector<TES3MP::PersistedPlayerIdentity> identityRecords(
        identityFile->records().begin(), identityFile->records().end());
    if (restoredState)
        for (const auto& player : restoredState->players())
        {
            auto record = std::find_if(identityRecords.begin(), identityRecords.end(), [&](const auto& value) {
                return value.claim.player == player.playerId() && value.claim.entity == player.entityId()
                    && value.claim.appearance == player.appearanceId();
            });
            if (record == identityRecords.end())
            {
                std::cerr << "persisted canonical player identity mismatch\n";
                return 2;
            }
            if (record->characterProfile.lifecycle() == TES3MP::CharacterLifecycle::EstablishedCharacter)
                record->savedPlayer = player;
        }

    auto playerIdentityResult = crypto && identityFile
        ? TES3MP::PlayerIdentityRegistry::create(*crypto, *identityFile, identityRecords, {})
        : std::variant<std::unique_ptr<TES3MP::PlayerIdentityRegistry>, TES3MP::PlayerIdentityError>(
              TES3MP::PlayerIdentityError::InvalidInitialState);
    auto* playerIdentityValue = std::get_if<std::unique_ptr<TES3MP::PlayerIdentityRegistry>>(&playerIdentityResult);
    auto playerIdentities = playerIdentityValue ? std::move(*playerIdentityValue) : nullptr;
    if (!playerIdentities || !persistenceFile->bindPlayerIdentities(*playerIdentities))
    {
        std::cerr << "canonical persistence identity composition failed\n";
        return 3;
    }

    const auto nativeImage
        = persistenceFile->prefix().latest() ? persistenceFile->prefix().latest()->nativeInventory()
                                             : std::span<const std::byte>{};
    std::unique_ptr<TES3MP::Native::InventoryHost> nativeHost;
    std::optional<TES3MP::CharacterContentCatalog> characterContent;
    TES3MP::ServerApp::NativeInventoryService* nativeInventory = nullptr;
    TES3MP::ServerApp::NativeEnvironmentService* nativeEnvironment = nullptr;
    try
    {
        nativeHost = std::make_unique<TES3MP::Native::InventoryHost>(config.nativeInventoryFile,
            config.contentManifest, *playerIdentities, *crypto, nativeImage, config.clearBountyOnGuardDeath);
        nativeInventory = &nativeHost->service();
        const auto zero = TES3MP::Turn32::fromValue(0);
        const TES3MP::Transform characterSpawn(
            config.spawnCell, config.spawnPositions.front(), TES3MP::Orientation3(zero, zero, zero));
        characterContent = nativeHost->characterContent(config.contentManifest.id(), characterSpawn, characterSpawn);
        nativeEnvironment = nativeHost->environment();
        if (!nativeEnvironment)
            throw std::invalid_argument("Native server requires an OpenMW environment descriptor");
        worldContent.world = nativeEnvironment->initialize(worldContent.world);
        worldContent.weather = *worldContent.world.weatherCatalog();
        if (const auto luaStatus = nativeHost->luaRuntimeStatus())
            std::cout << "native lua admitted: scripts=" << luaStatus->admittedScripts
                      << " locals=" << luaStatus->localObjects << " tick=" << luaStatus->committedTick
                      << " bytes=" << luaStatus->imageBytes << '\n'
                      << std::flush;
    }
    catch (const std::exception& error)
    {
        std::cerr << "native runtime startup failed: " << error.what() << '\n';
        return 2;
    }

    if (const auto* restoredWorld = persistenceFile->restoredWorld())
    {
        if (!restoredWorld->weatherCatalog() || !restoredWorld->weather()
            || *restoredWorld->weatherCatalog() != worldContent.weather)
        {
            std::cerr << "persisted weather catalog validation failed\n";
            return 2;
        }
        auto restored = TES3MP::restoreCanonicalWorldState(*worldContent.weather, restoredWorld->time(),
            *restoredWorld->weatherCatalog(), *restoredWorld->weather());
        auto* world = std::get_if<TES3MP::CanonicalWorldState>(&restored);
        if (!world)
        {
            std::cerr << "persisted world state validation failed\n";
            return 2;
        }
        worldContent.world = std::move(*world);
    }
    else if (persistenceFile->prefix().latest())
    {
        std::cerr << "persisted world time/weather domain is missing\n";
        return 2;
    }
    try
    {
        nativeEnvironment->validate(worldContent.world);
    }
    catch (const std::exception& error)
    {
        std::cerr << "native environment recovery failed: " << error.what() << '\n';
        return 2;
    }

    auto outboundPolicy = TES3MP::OutboundQueuePolicy{};
    outboundPolicy.latestRateBurst = 16;
    outboundPolicy.consecutiveBlockLimit = 32;
    outboundPolicy.blockedDeadlineMilliseconds = 5000;
    auto queues = TES3MP::OutboundQueueSet::create(outboundPolicy, connectionCapacity, queueTelemetry);
    const auto timeoutNanoseconds = config.disconnectGraceMilliseconds * 1'000'000;
    auto timeouts = TES3MP::SessionTimeoutPolicy::create(timeoutNanoseconds, timeoutNanoseconds, timeoutNanoseconds);
    const std::array<TES3MP::CapabilityId, 1> optionalCapabilities{ TES3MP::vrPoseCapability() };
    auto offer = TES3MP::CapabilityOffer::create(
        TES3MP::currentProtocolVersionRange(), optionalCapabilities, {}, config.contentManifest.id());

    std::vector<TES3MP::Transform> spawns{ characterContent->creationSpawn() };
    TES3MP::NullMetricSink metrics;
    TES3MP::NullStructuredEventSink events;
    TES3MP::Observability observability(metrics, events);

    auto initialState = restoredState
        ? std::move(*restoredState)
        : std::get<TES3MP::CanonicalServerState>(TES3MP::createCanonicalServerState({}, {}));
    const auto restoredVersion
        = persistenceFile->restoredStateVersion().value_or(TES3MP::CanonicalStateVersion::initial());
    const auto restoredRevision
        = persistenceFile->restoredCanonicalRevision().value_or(TES3MP::CanonicalRevision::initial());
    const auto restoredTick = persistenceFile->restoredCheckpointTick().value_or(TES3MP::ServerTick::initial());
    TES3MP::CanonicalCommandReducer reducer(std::move(initialState), restoredVersion, restoredRevision, restoredTick,
        observability, config.contentManifest);
    if (!reducer.configureDurability(*persistenceFile, &worldContent.world, nativeInventory))
    {
        std::cerr << "canonical persistence composition failed\n";
        return 3;
    }

    const auto nextTick = worldContent.world.time().lastAdvanceTick.next();
    if (!nextTick)
    {
        std::cerr << "persisted checkpoint tick is exhausted\n";
        return 2;
    }
    TES3MP::ServerCommandIntakeCoordinator intake(
        clock, observability, clock.now(), *nextTick, TES3MP::IngressOrdinal::initial(), TES3MP::TickEpoch::NextTick);
    auto joins = TES3MP::AuthenticatedJoinCoordinator::create(
        spawns, config.contentManifest, *TES3MP::SessionId::fromValue(1), *playerIdentities, reducer);
    auto lifecycle
        = TES3MP::ServerLifecycleCoordinator::create(config.disconnectGraceMilliseconds * 1'000'000, reducer);
    if (!crypto || !limiter || !joinProvider || !resumeStore || !identityFile || !playerIdentities || !queues
        || !timeouts || !joins || !lifecycle || !std::holds_alternative<TES3MP::CapabilityOffer>(offer))
    {
        std::cerr << "server composition failed\n";
        return 3;
    }

    TES3MP::SharedServerAuthenticationService authentication(
        *limiter, *joinProvider, *resumeStore, clock, playerIdentities.get());
    TES3MP::ServerApp::ConnectionSessionCoordinator sessions(clock, observability, *timeouts,
        std::get<TES3MP::CapabilityOffer>(std::move(offer)), authentication, *queues, connectionCapacity,
        &*characterContent, &worldContent.world, nativeInventory);
    TES3MP::ServerApp::ServerApplication application(*factory.runtime, config,
        { sessions, *joins, *crypto, *queues, clock, intake, reducer, *lifecycle, &worldContent.world, nativeInventory,
            nativeEnvironment });
    if (!application.start())
    {
        std::cerr << application.failure() << '\n';
        return 3;
    }

    std::signal(SIGINT, requestStop);
    std::signal(SIGTERM, requestStop);
    std::cout << "server started\n" << std::flush;
    HighResSleeper sleeper;
    while (stopRequested == 0)
    {
        const auto pollMilliseconds = std::min(config.tickIntervalMilliseconds, std::uint64_t{ 2 });
        const auto wakeDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(pollMilliseconds);
        if (!application.pump(intake.nextTick()))
        {
            std::cerr << application.failure() << '\n';
            return 3;
        }
        if (const auto evidence = queueTelemetry.takeDrainEvidence())
            std::cout << "{\"event\":\"queue_drain\",\"reliable_high_water_messages\":"
                      << evidence->reliableHighWaterMessages
                      << ",\"reliable_high_water_bytes\":" << evidence->reliableHighWaterBytes
                      << ",\"latest_high_water_messages\":" << evidence->latestHighWaterMessages
                      << ",\"latest_high_water_bytes\":" << evidence->latestHighWaterBytes
                      << ",\"final_reliable_messages\":0,\"final_reliable_bytes\":0,"
                         "\"final_latest_messages\":0,\"final_latest_bytes\":0}"
                      << std::endl;
        if (!application.hasOverdueTicks())
            sleeper.sleepUntil(wakeDeadline);
    }
    if (!application.stop())
    {
        std::cerr << application.failure() << '\n';
        return 3;
    }
    if (!persistenceFile->flush())
    {
        std::cerr << "canonical persistence final flush failed\n";
        return 3;
    }
    if (const auto luaStatus = nativeHost->luaRuntimeStatus())
        std::cout << "native lua final: scripts=" << luaStatus->admittedScripts
                  << " locals=" << luaStatus->localObjects << " tick=" << luaStatus->committedTick
                  << " bytes=" << luaStatus->imageBytes << '\n'
                  << std::flush;
    std::cout << "server stopped\n";
    return 0;
}
