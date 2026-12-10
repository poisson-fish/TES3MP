#include "canonical_persistence_file.hpp"

#include <tes3mp/observability.hpp>
#include <tes3mp/server_command_reducer.hpp>
#include <tes3mp/test_support/test_runner.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string_view>
#include <vector>

namespace
{
    using namespace TES3MP;
    using namespace TES3MP::ServerApp;

    template <class T>
    T id(std::uint64_t value)
    {
        return T::fromValue(value).value();
    }

    CellId interiorCell(std::uint64_t raw = 7)
    {
        return CellId::interior(id<CellSpaceId>(DerivedInteriorCellSpaceTag | raw));
    }

    class TemporaryDirectory
    {
    public:
        TemporaryDirectory()
        {
            const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
            mPath = std::filesystem::temp_directory_path() / ("tes3mp-persistence-" + std::to_string(suffix));
            std::filesystem::create_directory(mPath);
        }
        ~TemporaryDirectory()
        {
            std::error_code ignored;
            std::filesystem::remove_all(mPath, ignored);
        }
        const std::filesystem::path& path() const noexcept { return mPath; }

    private:
        std::filesystem::path mPath;
    };

    CanonicalPersistenceIdentity identity(std::uint64_t configuration = 1, std::uint64_t seedWord = 4)
    {
        std::array<std::byte, 32> configurationBytes{};
        configurationBytes[0] = static_cast<std::byte>(configuration);
        const std::array seeds{ PersistenceSeed{ 1, { seedWord, 3, 2, 1 } } };
        return CanonicalPersistenceIdentity::create(
            testContentManifestId(), ServerConfigurationId::fromBytes(configurationBytes).value(), seeds)
            .value();
    }

    CanonicalPlayerEntityState player()
    {
        const auto zero = Turn32::fromValue(0);
        return CanonicalPlayerEntityState(id<PlayerId>(1), id<EntityId>(2), id<AppearanceId>(1),
            Transform(interiorCell(), Position3(10, 20, 30), Orientation3(zero, zero, zero)),
            LinearVelocity3(0, 0, 0), id<EntityRevision>(1), id<AuthorityEpoch>(1), ServerTick::initial());
    }

    CanonicalWorldState worldState(std::uint32_t count)
    {
        CanonicalWorldTimeState time;
        time.day = static_cast<std::uint8_t>(count);
        time.month = 6;
        time.year = 427;
        time.millisecondsSinceMidnight = count * 1000;
        time.timeScaleUnits = count * WorldTimeScaleUnitsPerOne;
        time.revision = id<WorldTimeRevision>(count);
        time.lastChangeTick = id<ServerTick>(count);
        time.lastAdvanceTick = id<ServerTick>(count);
        return *CanonicalWorldState::create(time);
    }

    bool commitJoin(CanonicalPersistenceFile& file, CanonicalWorldState* world = nullptr, std::uint64_t tick = 1)
    {
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        auto empty = std::get<CanonicalServerState>(createCanonicalServerState({}, {}));
        CanonicalCommandReducer reducer(std::move(empty), observability, testContentManifest());
        if (!reducer.configureDurability(file, world))
            return false;
        CanonicalSessionProgress session(
            id<SessionId>(1), id<SessionGeneration>(1), id<PlayerId>(1), id<EntityId>(2), std::nullopt);
        auto prepared = reducer.prepareJoin(player(), session, id<ServerTick>(tick));
        return prepared && reducer.commit(std::move(*prepared));
    }

    bool advance(CanonicalPersistenceFile& file, CanonicalWorldState& world, std::uint64_t firstTick,
        std::uint64_t lastTick)
    {
        NullMetricSink metrics;
        NullStructuredEventSink events;
        Observability observability(metrics, events);
        auto restored = file.restoredState();
        if (!restored || !file.restoredStateVersion() || !file.restoredCanonicalRevision()
            || !file.restoredCheckpointTick())
            return false;
        CanonicalCommandReducer reducer(std::move(*restored), *file.restoredStateVersion(),
            *file.restoredCanonicalRevision(), *file.restoredCheckpointTick(), observability, testContentManifest());
        if (!reducer.configureDurability(file, &world))
            return false;
        CanonicalSessionProgress session(
            id<SessionId>(1), id<SessionGeneration>(2), id<PlayerId>(1), id<EntityId>(2), std::nullopt);
        auto resumed = reducer.prepareResume(session, id<ServerTick>(firstTick));
        if (!resumed || !reducer.commit(std::move(*resumed)))
            return false;
        const auto zero = Turn32::fromValue(0);
        for (std::uint64_t tick = firstTick + 1; tick <= lastTick; ++tick)
        {
            auto prepared = reducer.preparePlayerSafePoint(id<PlayerId>(1),
                Transform(interiorCell(), Position3(static_cast<std::int64_t>(tick), 20, 30),
                    Orientation3(zero, zero, zero)),
                id<ServerTick>(tick));
            if (!prepared || !reducer.commit(std::move(*prepared)))
                return false;
        }
        return true;
    }

    std::vector<char> readBytes(const std::filesystem::path& path)
    {
        std::ifstream stream(path, std::ios::binary);
        return { std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
    }

    void writeBytes(const std::filesystem::path& path, std::span<const char> bytes)
    {
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

    bool matchesWorld(const CanonicalPersistenceFile& file, std::uint32_t count, CanonicalChecksum checksum)
    {
        const auto* world = file.restoredWorld();
        const auto* latest = file.prefix().latest();
        return world && latest && world->time().day == count
            && world->time().timeScaleUnits == count * WorldTimeScaleUnitsPerOne
            && latest->canonicalChecksum() == checksum
            && canonicalDurableStateChecksumV1(latest->stateVersion(), latest->checkpointTick(), latest->players(),
                   latest->world(), latest->nativeInventory())
            == checksum;
    }
}

TES3MP_TEST_CASE("server_app.persistence_file.round_trip_session_independent_prefix")
{
    TemporaryDirectory directory;
    const auto path = directory.path() / "world.t3p";
    auto opened = CanonicalPersistenceFile::open(path, identity());
    auto* file = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&opened);
    TES3MP_REQUIRE(file && commitJoin(**file) && std::filesystem::exists(path));
    file->reset();

    auto reopened = CanonicalPersistenceFile::open(path, identity());
    auto* restoredFile = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&reopened);
    TES3MP_REQUIRE(restoredFile != nullptr);
    const auto restored = (*restoredFile)->restoredState();
    TES3MP_REQUIRE(restored && restored->players().size() == 1 && restored->activeSessions().empty());
    TES3MP_REQUIRE(restored->players().front() == player());
    TES3MP_REQUIRE((*restoredFile)->restoredStateVersion() == id<CanonicalStateVersion>(1));
    TES3MP_REQUIRE((*restoredFile)->restoredCanonicalRevision() == id<CanonicalRevision>(1));
    TES3MP_REQUIRE((*restoredFile)->restoredCheckpointTick() == id<ServerTick>(1));
    TES3MP_REQUIRE((*restoredFile)->prefix().transactions().size() == 1);
}

TES3MP_TEST_CASE("server_app.persistence_file.round_trip_world_time")
{
    TemporaryDirectory directory;
    const auto path = directory.path() / "world.t3p";
    auto expectedWorld = worldState(2);
    auto opened = CanonicalPersistenceFile::open(path, identity());
    auto* file = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&opened);
    TES3MP_REQUIRE(file && commitJoin(**file, &expectedWorld, 2));
    file->reset();

    auto reopened = CanonicalPersistenceFile::open(path, identity());
    auto* restoredFile = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&reopened);
    TES3MP_REQUIRE(restoredFile && (*restoredFile)->restoredWorld() != nullptr);
    const auto* latest = (*restoredFile)->prefix().latest();
    TES3MP_REQUIRE(latest != nullptr);
    TES3MP_REQUIRE(*(*restoredFile)->restoredWorld() == expectedWorld);
    TES3MP_REQUIRE(latest->canonicalChecksum()
        == canonicalDurableStateChecksumV1(latest->stateVersion(), latest->checkpointTick(), latest->players(),
            latest->world(), latest->nativeInventory()));
}

TES3MP_TEST_CASE("server_app.persistence_file.corruption_truncation_and_identity_mismatch")
{
    TemporaryDirectory directory;
    const auto path = directory.path() / "world.t3p";
    auto opened = CanonicalPersistenceFile::open(path, identity());
    auto* file = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&opened);
    TES3MP_REQUIRE(file && commitJoin(**file));
    file->reset();

    const auto valid = readBytes(path);
    auto corrupted = valid;
    corrupted[corrupted.size() / 2] ^= 0x20;
    writeBytes(path, corrupted);
    auto corruptResult = CanonicalPersistenceFile::open(path, identity());
    TES3MP_REQUIRE(std::holds_alternative<CanonicalPersistenceFileError>(corruptResult));

    writeBytes(path, std::span(valid).first(valid.size() - 3));
    auto truncatedResult = CanonicalPersistenceFile::open(path, identity());
    TES3MP_REQUIRE(std::holds_alternative<CanonicalPersistenceFileError>(truncatedResult));

    writeBytes(path, valid);
    auto mismatchResult = CanonicalPersistenceFile::open(path, identity(2));
    auto seedMismatchResult = CanonicalPersistenceFile::open(path, identity(1, 9));
    TES3MP_REQUIRE(
        std::get<CanonicalPersistenceFileError>(mismatchResult) == CanonicalPersistenceFileError::IdentityMismatch);
    TES3MP_REQUIRE(
        std::get<CanonicalPersistenceFileError>(seedMismatchResult) == CanonicalPersistenceFileError::IdentityMismatch);
}

TES3MP_TEST_CASE("server_app.persistence_file.stale_uncommitted_tmp_never_replaces")
{
    TemporaryDirectory directory;
    const auto path = directory.path() / "world.t3p";
    auto opened = CanonicalPersistenceFile::open(path, identity());
    auto* file = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&opened);
    TES3MP_REQUIRE(file && commitJoin(**file));
    file->reset();

    auto temporary = path;
    temporary += ".tmp";
    const std::array junk{ 'u', 'n', 'c', 'o', 'm', 'm', 'i', 't', 't', 'e', 'd' };
    writeBytes(temporary, junk);

    auto reopened = CanonicalPersistenceFile::open(path, identity());
    auto* restored = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&reopened);
    TES3MP_REQUIRE(restored && (*restored)->prefix().transactions().size() == 1 && !std::filesystem::exists(temporary));
}

TES3MP_TEST_CASE("server_app.persistence_file.native_snapshots_keep_previous_and_latest")
{
    TemporaryDirectory directory;
    const auto path = directory.path() / "native.t3p";
    auto opened = CanonicalPersistenceFile::open(path, identity());
    auto* file = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&opened);
    TES3MP_REQUIRE(file != nullptr);

    NullMetricSink metrics;
    NullStructuredEventSink events;
    Observability observability(metrics, events);
    auto empty = std::get<CanonicalServerState>(createCanonicalServerState({}, {}));
    CanonicalCommandReducer reducer(std::move(empty), observability, testContentManifest());
    auto joined = reducer.prepareJoin(player(),
        CanonicalSessionProgress(
            id<SessionId>(1), id<SessionGeneration>(1), id<PlayerId>(1), id<EntityId>(2), std::nullopt),
        id<ServerTick>(1));
    TES3MP_REQUIRE(joined && reducer.commit(std::move(*joined)));

    std::vector<std::byte> image(256 * 1024, std::byte{ 0x5a });
    for (std::uint64_t tick = 1; tick <= 18; ++tick)
    {
        if (tick > 1)
        {
            auto prepared = reducer.preparePlayerSafePoint(id<PlayerId>(1),
                Transform(player().transform().cell(), Position3(static_cast<std::int64_t>(tick), 20, 30),
                    player().transform().orientation()),
                id<ServerTick>(tick));
            TES3MP_REQUIRE(prepared && reducer.commit(std::move(*prepared)));
        }
        image.front() = static_cast<std::byte>(tick);
        TES3MP_REQUIRE((*file)->commit(reducer.latestPublication(), reducer.canonicalRevision(), {}, nullptr, image)
            == CanonicalDurabilityResult::Committed);
        const auto& prefix = (*file)->prefix();
        TES3MP_REQUIRE(prefix.transactions().size() == (tick == 1 ? 1u : 2u));
        TES3MP_REQUIRE(prefix.latest()->checkpointTick() == id<ServerTick>(tick));
        TES3MP_REQUIRE(prefix.latest()->nativeInventory().size() == image.size());
        TES3MP_REQUIRE(prefix.latest()->nativeInventory().front() == image.front());
        if (tick > 1)
        {
            TES3MP_REQUIRE(prefix.checkpoint()->checkpointTick() == id<ServerTick>(tick - 1));
            TES3MP_REQUIRE(prefix.checkpoint()->nativeInventory().front() == static_cast<std::byte>(tick - 1));
        }
    }

    const auto expected = (*file)->prefix();
    const auto committed = readBytes(path);
    file->reset();

    auto temporary = path;
    temporary += ".tmp";
    writeBytes(temporary, std::span(committed).first(committed.size() / 2));
    auto reopened = CanonicalPersistenceFile::open(path, identity());
    const auto* restored = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&reopened);
    TES3MP_REQUIRE(restored && (*restored)->prefix() == expected && !std::filesystem::exists(temporary));
}

TES3MP_TEST_CASE("server_app.persistence_file.bounded_compaction")
{
    TemporaryDirectory directory;
    const auto path = directory.path() / "world.t3p";
    auto state = worldState(1);
    auto opened = CanonicalPersistenceFile::open(path, identity());
    auto* file = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&opened);
    TES3MP_REQUIRE(file && commitJoin(**file, &state));
    TES3MP_REQUIRE(advance(**file, state, 2, 41));
    TES3MP_REQUIRE((*file)->prefix().transactions().size() <= MaximumPersistenceTransactions);
    TES3MP_REQUIRE((*file)->prefix().journal().size() <= MaximumPersistenceJournalTransactions);
    TES3MP_REQUIRE((*file)->prefix().checkpoint() != nullptr);
    TES3MP_REQUIRE((*file)->prefix().checkpoint()->checkpointTick() == id<ServerTick>(37));
    TES3MP_REQUIRE((*file)->prefix().latest()->checkpointTick() == id<ServerTick>(41));
}

TES3MP_TEST_CASE("server_app.persistence_file.crash_cuts_preserve_world_state")
{
    TemporaryDirectory directory;
    const auto path = directory.path() / "world.t3p";
    auto previousWorld = worldState(1);
    auto opened = CanonicalPersistenceFile::open(path, identity());
    auto* file = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&opened);
    TES3MP_REQUIRE(file && commitJoin(**file, &previousWorld));
    const auto previousBytes = readBytes(path);
    const auto previousChecksum = (*file)->prefix().latest()->canonicalChecksum();

    auto nextWorld = worldState(2);
    TES3MP_REQUIRE(advance(**file, nextWorld, 2, 2));
    const auto nextBytes = readBytes(path);
    const auto nextChecksum = (*file)->prefix().latest()->canonicalChecksum();
    file->reset();

    auto temporary = path;
    temporary += ".tmp";
    for (std::size_t cut = 0; cut <= nextBytes.size(); ++cut)
    {
        writeBytes(path, previousBytes);
        writeBytes(temporary, std::span(nextBytes).first(cut));
        auto recovered = CanonicalPersistenceFile::open(path, identity());
        auto* recoveredFile = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&recovered);
        TES3MP_REQUIRE(recoveredFile && matchesWorld(**recoveredFile, 1, previousChecksum));
    }

    writeBytes(path, nextBytes);
    writeBytes(temporary, previousBytes);
    auto recovered = CanonicalPersistenceFile::open(path, identity());
    auto* recoveredFile = std::get_if<std::unique_ptr<CanonicalPersistenceFile>>(&recovered);
    TES3MP_REQUIRE(recoveredFile && matchesWorld(**recoveredFile, 2, nextChecksum));
}
