#ifndef TES3MP_WORLD_STATE_HPP
#define TES3MP_WORLD_STATE_HPP

#include "content_identity.hpp"
#include "deterministic_random.hpp"
#include "wait_rest.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace TES3MP
{
    inline constexpr std::size_t MaximumNativeEnvironmentBytes = 512 * 1024;
    inline constexpr std::size_t MaximumWeatherIdentities = 256;
    inline constexpr std::size_t MaximumWeatherRegions = 4'096;
    inline constexpr std::size_t MaximumWeatherEligibilityEntries = 65'536;
    inline constexpr std::uint64_t MaximumWeatherTimingTicks = 1'000'000'000;
    inline constexpr std::uint32_t WorldMillisecondsPerHour = 3'600'000;
    inline constexpr std::uint32_t WorldMillisecondsPerDay = 24 * WorldMillisecondsPerHour;
    inline constexpr std::uint32_t WorldTimeScaleUnitsPerOne = 1'000;
    inline constexpr std::uint32_t MaximumWorldTimeScaleUnits = 1'000'000;

    struct WeatherRegionCatalogEntry
    {
        WeatherRegionId id;
        WeatherId initialWeather;
        std::uint64_t selectionIntervalTicks = 0;
        std::uint64_t transitionDurationTicks = 0;
        std::vector<WeatherId> eligibleWeather;
        friend bool operator==(const WeatherRegionCatalogEntry&, const WeatherRegionCatalogEntry&) noexcept = default;
    };

    class WeatherCatalog
    {
    public:
        static std::optional<WeatherCatalog> create(ContentManifestId manifest,
            std::span<const WeatherId> weather, std::span<const WeatherRegionCatalogEntry> regions) noexcept;
        constexpr ContentManifestId manifest() const noexcept { return mManifest; }
        std::span<const WeatherId> weather() const noexcept { return mWeather; }
        std::span<const WeatherRegionCatalogEntry> regions() const noexcept { return mRegions; }
        bool contains(WeatherId id) const noexcept;
        const WeatherRegionCatalogEntry* findRegion(WeatherRegionId id) const noexcept;
        friend bool operator==(const WeatherCatalog&, const WeatherCatalog&) noexcept = default;

    private:
        WeatherCatalog(ContentManifestId manifest, std::vector<WeatherId> weather,
            std::vector<WeatherRegionCatalogEntry> regions) noexcept
            : mManifest(manifest)
            , mWeather(std::move(weather))
            , mRegions(std::move(regions))
        {
        }
        ContentManifestId mManifest;
        std::vector<WeatherId> mWeather;
        std::vector<WeatherRegionCatalogEntry> mRegions;
    };

    struct CanonicalWorldTimeState
    {
        std::uint8_t day = 1;
        std::uint8_t month = 0;
        std::int32_t year = 0;
        std::uint32_t millisecondsSinceMidnight = 0;
        std::uint32_t timeScaleUnits = 30 * WorldTimeScaleUnitsPerOne;
        std::uint16_t subMillisecondRemainder = 0;
        WorldTimeRevision revision = WorldTimeRevision::initial();
        ServerTick lastChangeTick = ServerTick::initial();
        ServerTick lastAdvanceTick = ServerTick::initial();
        // Engine elapsed days are independent of the epoch date.
        std::optional<std::uint32_t> daysPassed;

        double hour() const noexcept
        {
            return static_cast<double>(millisecondsSinceMidnight) / WorldMillisecondsPerHour;
        }
        double timeScale() const noexcept { return static_cast<double>(timeScaleUnits) / WorldTimeScaleUnitsPerOne; }
        friend constexpr bool operator==(const CanonicalWorldTimeState&, const CanonicalWorldTimeState&) noexcept
            = default;
    };

    struct CanonicalWeatherRegionState
    {
        WeatherRegionId region;
        WeatherId currentWeather;
        WeatherId targetWeather;
        ServerTick transitionStartTick = ServerTick::initial();
        ServerTick transitionEndTick = ServerTick::initial();
        ServerTick nextSelectionTick = ServerTick::initial();
        WeatherRevision revision = WeatherRevision::initial();
        ServerTick lastChangeTick = ServerTick::initial();
        friend constexpr bool operator==(CanonicalWeatherRegionState, CanonicalWeatherRegionState) noexcept = default;
    };

    struct CanonicalWeatherState
    {
        std::vector<CanonicalWeatherRegionState> regions;
        RandomStateV1 randomState;
        ServerTick lastAdvanceTick = ServerTick::initial();
        // Opaque app-owned engine state. Time/weather above are committed wire
        // projections; only the native environment service may advance this domain.
        std::vector<std::byte> nativeEnvironment;

        friend bool operator==(const CanonicalWeatherState&, const CanonicalWeatherState&) noexcept = default;
    };

    class CanonicalWorldState
    {
    public:
        static std::optional<CanonicalWorldState> create(CanonicalWorldTimeState time) noexcept;
        static std::optional<CanonicalWorldState> create(
            CanonicalWorldTimeState time, WeatherCatalog weatherCatalog, CanonicalWeatherState weather) noexcept;
        static std::optional<CanonicalWorldState> initial(
            CanonicalWorldTimeState time, WeatherCatalog weatherCatalog, RandomStateV1 weatherRandomState) noexcept;

        constexpr const CanonicalWorldTimeState& time() const noexcept { return mTime; }
        const std::optional<WeatherCatalog>& weatherCatalog() const noexcept { return mWeatherCatalog; }
        const std::optional<CanonicalWeatherState>& weather() const noexcept { return mWeather; }
        const CanonicalWeatherRegionState* findWeather(WeatherRegionId region) const noexcept;
        friend bool operator==(const CanonicalWorldState&, const CanonicalWorldState&) noexcept = default;

    private:
        CanonicalWorldState(CanonicalWorldTimeState time,
            std::optional<WeatherCatalog> weatherCatalog = std::nullopt,
            std::optional<CanonicalWeatherState> weather = std::nullopt) noexcept
            : mTime(time)
            , mWeatherCatalog(std::move(weatherCatalog))
            , mWeather(std::move(weather))
        {
        }
        CanonicalWorldTimeState mTime;
        std::optional<WeatherCatalog> mWeatherCatalog;
        std::optional<CanonicalWeatherState> mWeather;
    };

    enum class CanonicalWorldMutationError : std::uint8_t
    {
        InvalidState,
        TickRegression,
        RevisionExhausted,
        ArithmeticOverflow,
        RevisionMismatch,
        CatalogMismatch,
        UnknownWeatherRegion,
        UnknownWeather,
        WeatherIneligible,
        WeatherRevisionMismatch,
    };

    using CanonicalWorldMutationResult = std::variant<CanonicalWorldState, CanonicalWorldMutationError>;

    CanonicalWorldMutationResult advanceCanonicalWorldTime(
        const CanonicalWorldState& state, ServerTick tick, std::uint64_t tickIntervalMilliseconds) noexcept;
    CanonicalWorldMutationResult advanceCanonicalWorldTimeByHours(
        const CanonicalWorldState& state, ServerTick tick, std::uint8_t hours) noexcept;
    CanonicalWorldMutationResult setCanonicalWorldTime(const CanonicalWorldState& state,
        WorldTimeRevision expectedRevision, CanonicalWorldTimeState replacement, ServerTick tick) noexcept;
    CanonicalWorldMutationResult setCanonicalWeather(const CanonicalWorldState& state, WeatherRegionId region,
        WeatherRevision expectedRevision, WeatherId target, ServerTick tick) noexcept;
    CanonicalWorldMutationResult advanceCanonicalWeather(const CanonicalWorldState& state, ServerTick tick) noexcept;
    CanonicalWorldMutationResult restoreCanonicalWorldState(const WeatherCatalog& expectedWeatherCatalog,
        CanonicalWorldTimeState time, const WeatherCatalog& restoredWeatherCatalog,
        CanonicalWeatherState weather) noexcept;
}

#endif
