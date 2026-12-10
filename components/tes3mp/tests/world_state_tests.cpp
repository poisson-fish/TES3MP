#include <tes3mp/world_state.hpp>
#include <tes3mp/test_support/test_runner.hpp>

#include <array>

namespace
{
    using namespace TES3MP;

    template <class T>
    T id(std::uint64_t value)
    {
        return T::fromValue(value).value();
    }

    CanonicalWorldState world()
    {
        CanonicalWorldTimeState time;
        time.day = 30;
        time.month = 11;
        time.year = 427;
        time.millisecondsSinceMidnight = 23 * WorldMillisecondsPerHour + 59 * 60 * 1000;
        time.timeScaleUnits = 30 * WorldTimeScaleUnitsPerOne;
        return CanonicalWorldState::create(time).value();
    }

    WeatherCatalog weatherCatalog()
    {
        const std::array weather{ id<WeatherId>(1), id<WeatherId>(2), id<WeatherId>(3) };
        const std::array regions{
            WeatherRegionCatalogEntry{ id<WeatherRegionId>(10), id<WeatherId>(1), 3, 2,
                { id<WeatherId>(1), id<WeatherId>(2) } },
            WeatherRegionCatalogEntry{ id<WeatherRegionId>(20), id<WeatherId>(2), 5, 3,
                { id<WeatherId>(2), id<WeatherId>(3) } },
        };
        return WeatherCatalog::create(testContentManifest().id(), weather, regions).value();
    }

    RandomStateV1 weatherRandom()
    {
        return Xoshiro256StarStar::fromWorldSeed(
            1234, *RandomStreamKey::fromValues(0x5745415448455231ULL, 0))
            .snapshot();
    }

    CanonicalWorldState weatherWorld()
    {
        return CanonicalWorldState::initial(CanonicalWorldTimeState{}, weatherCatalog(), weatherRandom()).value();
    }

    bool time_advances_exactly_across_calendar_boundaries()
    {
        const auto advanced = advanceCanonicalWorldTime(world(), id<ServerTick>(125), 16);
        const auto* result = std::get_if<CanonicalWorldState>(&advanced);
        return result && result->time().year == 428 && result->time().month == 0 && result->time().day == 1
            && result->time().millisecondsSinceMidnight == 0 && result->time().revision.value() == 2
            && result->time().lastChangeTick == id<ServerTick>(125)
            && result->time().lastAdvanceTick == id<ServerTick>(125);
    }

    bool wait_rest_time_jump_is_single_revisioned_and_bounded()
    {
        const auto before = world();
        const auto advanced = advanceCanonicalWorldTimeByHours(before, id<ServerTick>(7), 2);
        const auto* result = std::get_if<CanonicalWorldState>(&advanced);
        return result && result->time().year == 428 && result->time().month == 0 && result->time().day == 1
            && result->time().millisecondsSinceMidnight == (60 + 59) * 60 * 1000
            && result->time().revision.value() == before.time().revision.value() + 1
            && result->time().lastChangeTick == id<ServerTick>(7)
            && result->time().lastAdvanceTick == id<ServerTick>(7)
            && std::get<CanonicalWorldMutationError>(
                   advanceCanonicalWorldTimeByHours(before, id<ServerTick>(7), 0))
                == CanonicalWorldMutationError::InvalidState
            && std::get<CanonicalWorldMutationError>(
                   advanceCanonicalWorldTimeByHours(before, id<ServerTick>(7), MaximumWaitRestHours + 1))
                == CanonicalWorldMutationError::InvalidState
            && before == world();
    }

    bool weather_catalog_and_typed_mutation_reject_invalid_combinations_atomically()
    {
        const std::array weather{ id<WeatherId>(1), id<WeatherId>(2) };
        const std::array badRegions{ WeatherRegionCatalogEntry{ id<WeatherRegionId>(1), id<WeatherId>(1), 3, 2,
            { id<WeatherId>(2), id<WeatherId>(3) } } };
        if (WeatherCatalog::create(testContentManifest().id(), weather, badRegions))
            return false;
        const auto initial = weatherWorld();
        const auto changed = setCanonicalWeather(initial, id<WeatherRegionId>(10), WeatherRevision::initial(),
            id<WeatherId>(2), id<ServerTick>(1));
        const auto* result = std::get_if<CanonicalWorldState>(&changed);
        const auto* region = result ? result->findWeather(id<WeatherRegionId>(10)) : nullptr;
        if (!region || region->currentWeather != id<WeatherId>(1) || region->targetWeather != id<WeatherId>(2)
            || region->transitionStartTick != id<ServerTick>(1) || region->transitionEndTick != id<ServerTick>(3)
            || region->revision.value() != 2)
            return false;
        return std::get<CanonicalWorldMutationError>(setCanonicalWeather(*result, id<WeatherRegionId>(10),
                   WeatherRevision::initial(), id<WeatherId>(1), id<ServerTick>(2)))
                == CanonicalWorldMutationError::WeatherRevisionMismatch
            && std::get<CanonicalWorldMutationError>(setCanonicalWeather(*result, id<WeatherRegionId>(10),
                   id<WeatherRevision>(2), id<WeatherId>(3), id<ServerTick>(2)))
                == CanonicalWorldMutationError::WeatherIneligible
            && std::get<CanonicalWorldMutationError>(setCanonicalWeather(*result, id<WeatherRegionId>(99),
                   id<WeatherRevision>(2), id<WeatherId>(1), id<ServerTick>(2)))
                == CanonicalWorldMutationError::UnknownWeatherRegion;
    }

    bool weather_restart_mid_transition_and_rng_replay_are_deterministic()
    {
        auto changed = setCanonicalWeather(weatherWorld(), id<WeatherRegionId>(10), WeatherRevision::initial(),
            id<WeatherId>(2), id<ServerTick>(1));
        auto* transition = std::get_if<CanonicalWorldState>(&changed);
        if (!transition)
            return false;
        auto midpoint = advanceCanonicalWeather(*transition, id<ServerTick>(2));
        const auto* persisted = std::get_if<CanonicalWorldState>(&midpoint);
        if (!persisted || persisted->findWeather(id<WeatherRegionId>(10))->currentWeather != id<WeatherId>(1))
            return false;
        CanonicalWorldState uninterrupted = *persisted;
        CanonicalWorldState restarted = *persisted;
        for (std::uint64_t tick = 3; tick <= 30; ++tick)
        {
            auto left = advanceCanonicalWeather(uninterrupted, id<ServerTick>(tick));
            auto right = advanceCanonicalWeather(restarted, id<ServerTick>(tick));
            const auto* leftState = std::get_if<CanonicalWorldState>(&left);
            const auto* rightState = std::get_if<CanonicalWorldState>(&right);
            if (!leftState || !rightState || *leftState != *rightState)
                return false;
            uninterrupted = *leftState;
            restarted = *rightState;
        }
        const auto* completed = uninterrupted.findWeather(id<WeatherRegionId>(10));
        return completed && completed->revision.value() > 2
            && uninterrupted.weather()->randomState != weatherRandom();
    }

    bool weather_restore_requires_exact_catalog()
    {
        const auto initial = weatherWorld();
        const std::array subset{ id<WeatherId>(1), id<WeatherId>(2) };
        const std::array regions{ WeatherRegionCatalogEntry{
            id<WeatherRegionId>(10), id<WeatherId>(1), 3, 2, { id<WeatherId>(1), id<WeatherId>(2) } } };
        const auto mismatched = WeatherCatalog::create(testContentManifest().id(), subset, regions).value();
        const auto bad = restoreCanonicalWorldState(
            weatherCatalog(), initial.time(), mismatched, *initial.weather());
        const auto ok = restoreCanonicalWorldState(
            weatherCatalog(), initial.time(), weatherCatalog(), *initial.weather());
        return std::get<CanonicalWorldMutationError>(bad) == CanonicalWorldMutationError::CatalogMismatch
            && std::holds_alternative<CanonicalWorldState>(ok)
            && std::get<CanonicalWorldState>(ok) == initial;
    }
}

TES3MP_TEST_CASE("server_core.world_state")
{
    TES3MP_REQUIRE(time_advances_exactly_across_calendar_boundaries());
    TES3MP_REQUIRE(wait_rest_time_jump_is_single_revisioned_and_bounded());
    TES3MP_REQUIRE(weather_catalog_and_typed_mutation_reject_invalid_combinations_atomically());
    TES3MP_REQUIRE(weather_restart_mid_transition_and_rng_replay_are_deterministic());
    TES3MP_REQUIRE(weather_restore_requires_exact_catalog());
}
