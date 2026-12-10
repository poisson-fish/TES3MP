#include <tes3mp/world_state.hpp>

#include <algorithm>
#include <limits>

namespace
{
    using namespace TES3MP;

    bool validTime(const CanonicalWorldTimeState& time) noexcept
    {
        return time.day >= 1 && time.day <= 31 && time.month <= 11 && time.year >= 0
            && time.millisecondsSinceMidnight < WorldMillisecondsPerDay
            && time.timeScaleUnits <= MaximumWorldTimeScaleUnits
            && time.subMillisecondRemainder < WorldTimeScaleUnitsPerOne && time.lastChangeTick <= time.lastAdvanceTick
            && (!time.daysPassed || *time.daysPassed <= 100000000);
    }

    bool eligible(const WeatherRegionCatalogEntry& region, WeatherId weather) noexcept
    {
        return std::ranges::find(region.eligibleWeather, weather) != region.eligibleWeather.end();
    }

    std::optional<ServerTick> addTicks(ServerTick tick, std::uint64_t amount) noexcept
    {
        if (amount > std::numeric_limits<std::uint64_t>::max() - tick.value())
            return std::nullopt;
        return ServerTick::fromValue(tick.value() + amount);
    }

    bool validWeatherState(const WeatherCatalog& catalog, const CanonicalWeatherState& weather) noexcept
    {
        if (weather.regions.size() != catalog.regions().size()
            || weather.nativeEnvironment.size() > MaximumNativeEnvironmentBytes)
            return false;
        for (std::size_t index = 0; index < weather.regions.size(); ++index)
        {
            const auto& state = weather.regions[index];
            const auto& declaration = catalog.regions()[index];
            if (state.region != declaration.id || !eligible(declaration, state.currentWeather)
                || !eligible(declaration, state.targetWeather) || state.lastChangeTick > weather.lastAdvanceTick
                || state.transitionStartTick > state.transitionEndTick
                || state.nextSelectionTick < state.transitionEndTick)
                return false;
            if (state.currentWeather == state.targetWeather
                && state.transitionStartTick != state.transitionEndTick)
                return false;
            if (state.currentWeather != state.targetWeather
                && (state.transitionStartTick == state.transitionEndTick
                    || state.lastChangeTick != state.transitionStartTick))
                return false;
        }
        return true;
    }

    std::optional<CanonicalWorldState> recreateWorld(
        const CanonicalWorldState& state, CanonicalWorldTimeState time) noexcept
    {
        if (state.weatherCatalog() && state.weather())
            return CanonicalWorldState::create(time, *state.weatherCatalog(), *state.weather());
        return CanonicalWorldState::create(time);
    }
}

namespace TES3MP
{
    std::optional<WeatherCatalog> WeatherCatalog::create(ContentManifestId manifest,
        std::span<const WeatherId> weather, std::span<const WeatherRegionCatalogEntry> regions) noexcept
    try
    {
        if (weather.empty() || weather.size() > MaximumWeatherIdentities || regions.empty()
            || regions.size() > MaximumWeatherRegions)
            return std::nullopt;
        std::vector<WeatherId> weatherCopy(weather.begin(), weather.end());
        for (std::size_t index = 0; index < weatherCopy.size(); ++index)
            if (std::ranges::find(std::span(weatherCopy).first(index), weatherCopy[index])
                != std::span(weatherCopy).first(index).end())
                return std::nullopt;
        std::vector<WeatherRegionCatalogEntry> regionCopy(regions.begin(), regions.end());
        std::size_t totalEligibility = 0;
        for (std::size_t index = 0; index < regionCopy.size(); ++index)
        {
            const auto& region = regionCopy[index];
            if (region.selectionIntervalTicks == 0 || region.transitionDurationTicks == 0
                || region.selectionIntervalTicks > MaximumWeatherTimingTicks
                || region.transitionDurationTicks > MaximumWeatherTimingTicks || region.eligibleWeather.empty()
                || region.eligibleWeather.size() > MaximumWeatherEligibilityEntries - totalEligibility
                || std::ranges::any_of(std::span(regionCopy).first(index),
                    [&](const auto& prior) { return prior.id == region.id; }))
                return std::nullopt;
            totalEligibility += region.eligibleWeather.size();
            for (std::size_t weatherIndex = 0; weatherIndex < region.eligibleWeather.size(); ++weatherIndex)
            {
                const auto id = region.eligibleWeather[weatherIndex];
                if (std::ranges::find(weatherCopy, id) == weatherCopy.end()
                    || std::ranges::find(std::span(region.eligibleWeather).first(weatherIndex), id)
                        != std::span(region.eligibleWeather).first(weatherIndex).end())
                    return std::nullopt;
            }
            if (!eligible(region, region.initialWeather))
                return std::nullopt;
        }
        return WeatherCatalog(manifest, std::move(weatherCopy), std::move(regionCopy));
    }
    catch (...)
    {
        return std::nullopt;
    }

    bool WeatherCatalog::contains(WeatherId id) const noexcept
    {
        return std::ranges::find(mWeather, id) != mWeather.end();
    }

    const WeatherRegionCatalogEntry* WeatherCatalog::findRegion(WeatherRegionId id) const noexcept
    {
        const auto found = std::ranges::find(mRegions, id, &WeatherRegionCatalogEntry::id);
        return found == mRegions.end() ? nullptr : &*found;
    }

    std::optional<CanonicalWorldState> CanonicalWorldState::create(CanonicalWorldTimeState time) noexcept
    {
        if (!validTime(time))
            return std::nullopt;
        return CanonicalWorldState(time);
    }

    std::optional<CanonicalWorldState> CanonicalWorldState::create(
        CanonicalWorldTimeState time, WeatherCatalog weatherCatalog, CanonicalWeatherState weather) noexcept
    try
    {
        if (!validTime(time) || !validWeatherState(weatherCatalog, weather))
            return std::nullopt;
        return CanonicalWorldState(time, std::move(weatherCatalog), std::move(weather));
    }
    catch (...)
    {
        return std::nullopt;
    }

    std::optional<CanonicalWorldState> CanonicalWorldState::initial(
        CanonicalWorldTimeState time, WeatherCatalog weatherCatalog, RandomStateV1 weatherRandomState) noexcept
    try
    {
        if (!validTime(time))
            return std::nullopt;
        CanonicalWeatherState weather{ {}, weatherRandomState, time.lastAdvanceTick };
        weather.regions.reserve(weatherCatalog.regions().size());
        for (const auto& region : weatherCatalog.regions())
        {
            const auto nextSelection = addTicks(time.lastAdvanceTick, region.selectionIntervalTicks);
            if (!nextSelection)
                return std::nullopt;
            weather.regions.push_back({ region.id, region.initialWeather, region.initialWeather,
                time.lastAdvanceTick, time.lastAdvanceTick, *nextSelection, WeatherRevision::initial(),
                time.lastAdvanceTick });
        }
        return create(time, std::move(weatherCatalog), std::move(weather));
    }
    catch (...)
    {
        return std::nullopt;
    }

    const CanonicalWeatherRegionState* CanonicalWorldState::findWeather(WeatherRegionId region) const noexcept
    {
        if (!mWeather)
            return nullptr;
        const auto found = std::ranges::find(mWeather->regions, region, &CanonicalWeatherRegionState::region);
        return found == mWeather->regions.end() ? nullptr : &*found;
    }

    CanonicalWorldMutationResult advanceCanonicalWorldTime(
        const CanonicalWorldState& state, ServerTick tick, std::uint64_t tickIntervalMilliseconds) noexcept
    try
    {
        if (state.weather() && !state.weather()->nativeEnvironment.empty())
            return CanonicalWorldMutationError::InvalidState;

        const auto& current = state.time();
        if (!validTime(current) || tick < current.lastAdvanceTick)
            return CanonicalWorldMutationError::TickRegression;
        if (tick == current.lastAdvanceTick)
            return state;
        const auto elapsedTicks = tick.value() - current.lastAdvanceTick.value();
        if (tickIntervalMilliseconds != 0
            && elapsedTicks > std::numeric_limits<std::uint64_t>::max() / tickIntervalMilliseconds)
            return CanonicalWorldMutationError::ArithmeticOverflow;
        const auto realMilliseconds = elapsedTicks * tickIntervalMilliseconds;
        if (current.timeScaleUnits != 0
            && realMilliseconds > (std::numeric_limits<std::uint64_t>::max() - current.subMillisecondRemainder)
                    / current.timeScaleUnits)
            return CanonicalWorldMutationError::ArithmeticOverflow;
        const auto scaled = realMilliseconds * current.timeScaleUnits + current.subMillisecondRemainder;
        const auto elapsedWorldMilliseconds = scaled / WorldTimeScaleUnitsPerOne;
        CanonicalWorldTimeState next = current;
        next.subMillisecondRemainder = static_cast<std::uint16_t>(scaled % WorldTimeScaleUnitsPerOne);
        next.lastAdvanceTick = tick;
        if (elapsedWorldMilliseconds != 0)
        {
            if (!current.revision.next())
                return CanonicalWorldMutationError::RevisionExhausted;
            if (elapsedWorldMilliseconds
                > std::numeric_limits<std::uint64_t>::max() - current.millisecondsSinceMidnight)
                return CanonicalWorldMutationError::ArithmeticOverflow;
            const auto total = static_cast<std::uint64_t>(current.millisecondsSinceMidnight) + elapsedWorldMilliseconds;
            const auto elapsedDays = total / WorldMillisecondsPerDay;
            next.millisecondsSinceMidnight = static_cast<std::uint32_t>(total % WorldMillisecondsPerDay);
            const auto currentDay = static_cast<std::uint64_t>(current.year) * 360
                + static_cast<std::uint64_t>(current.month) * 30 + current.day - 1;
            if (elapsedDays
                > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) * 360 + 359 - currentDay)
                return CanonicalWorldMutationError::ArithmeticOverflow;
            const auto absoluteDay = currentDay + elapsedDays;
            next.year = static_cast<std::int32_t>(absoluteDay / 360);
            next.month = static_cast<std::uint8_t>((absoluteDay % 360) / 30);
            next.day = static_cast<std::uint8_t>((absoluteDay % 30) + 1);
            next.revision = *current.revision.next();
            next.lastChangeTick = tick;
        }
        auto result = recreateWorld(state, next);
        return result ? CanonicalWorldMutationResult(std::move(*result))
                      : CanonicalWorldMutationResult(CanonicalWorldMutationError::InvalidState);
    }
    catch (...)
    {
        return CanonicalWorldMutationError::InvalidState;
    }

    CanonicalWorldMutationResult advanceCanonicalWorldTimeByHours(
        const CanonicalWorldState& state, ServerTick tick, std::uint8_t hours) noexcept
    try
    {
        if (state.weather() && !state.weather()->nativeEnvironment.empty())
            return CanonicalWorldMutationError::InvalidState;

        const auto& current = state.time();
        if (!validTime(current) || hours == 0 || hours > MaximumWaitRestHours)
            return CanonicalWorldMutationError::InvalidState;
        if (tick < current.lastAdvanceTick)
            return CanonicalWorldMutationError::TickRegression;
        const auto revision = current.revision.next();
        if (!revision)
            return CanonicalWorldMutationError::RevisionExhausted;

        const auto elapsed = static_cast<std::uint64_t>(hours) * WorldMillisecondsPerHour;
        const auto total = static_cast<std::uint64_t>(current.millisecondsSinceMidnight) + elapsed;
        const auto elapsedDays = total / WorldMillisecondsPerDay;
        const auto currentDay = static_cast<std::uint64_t>(current.year) * 360
            + static_cast<std::uint64_t>(current.month) * 30 + current.day - 1;
        if (elapsedDays
            > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) * 360 + 359 - currentDay)
            return CanonicalWorldMutationError::ArithmeticOverflow;
        const auto absoluteDay = currentDay + elapsedDays;
        CanonicalWorldTimeState next = current;
        next.millisecondsSinceMidnight = static_cast<std::uint32_t>(total % WorldMillisecondsPerDay);
        next.year = static_cast<std::int32_t>(absoluteDay / 360);
        next.month = static_cast<std::uint8_t>((absoluteDay % 360) / 30);
        next.day = static_cast<std::uint8_t>((absoluteDay % 30) + 1);
        next.revision = *revision;
        next.lastChangeTick = tick;
        next.lastAdvanceTick = tick;
        auto result = recreateWorld(state, next);
        return result ? CanonicalWorldMutationResult(std::move(*result))
                      : CanonicalWorldMutationResult(CanonicalWorldMutationError::InvalidState);
    }
    catch (...)
    {
        return CanonicalWorldMutationError::InvalidState;
    }

    CanonicalWorldMutationResult setCanonicalWorldTime(const CanonicalWorldState& state,
        WorldTimeRevision expectedRevision, CanonicalWorldTimeState replacement, ServerTick tick) noexcept
    try
    {
        if (state.weather() && !state.weather()->nativeEnvironment.empty())
            return CanonicalWorldMutationError::InvalidState;

        const auto& current = state.time();
        if (current.revision != expectedRevision)
            return CanonicalWorldMutationError::RevisionMismatch;
        if (tick < current.lastAdvanceTick || tick < current.lastChangeTick)
            return CanonicalWorldMutationError::TickRegression;
        const auto revision = current.revision.next();
        if (!revision)
            return CanonicalWorldMutationError::RevisionExhausted;
        replacement.revision = *revision;
        replacement.lastChangeTick = tick;
        replacement.lastAdvanceTick = tick;
        if (!validTime(replacement))
            return CanonicalWorldMutationError::InvalidState;
        auto result = recreateWorld(state, replacement);
        return result ? CanonicalWorldMutationResult(std::move(*result))
                      : CanonicalWorldMutationResult(CanonicalWorldMutationError::InvalidState);
    }
    catch (...)
    {
        return CanonicalWorldMutationError::InvalidState;
    }

    CanonicalWorldMutationResult setCanonicalWeather(const CanonicalWorldState& state, WeatherRegionId region,
        WeatherRevision expectedRevision, WeatherId target, ServerTick tick) noexcept
    try
    {
        if (state.weather() && !state.weather()->nativeEnvironment.empty())
            return CanonicalWorldMutationError::InvalidState;

        if (!state.weatherCatalog() || !state.weather())
            return CanonicalWorldMutationError::UnknownWeatherRegion;
        const auto* declaration = state.weatherCatalog()->findRegion(region);
        const auto* current = state.findWeather(region);
        if (!declaration || !current)
            return CanonicalWorldMutationError::UnknownWeatherRegion;
        if (!state.weatherCatalog()->contains(target))
            return CanonicalWorldMutationError::UnknownWeather;
        if (!eligible(*declaration, target))
            return CanonicalWorldMutationError::WeatherIneligible;
        if (current->revision != expectedRevision)
            return CanonicalWorldMutationError::WeatherRevisionMismatch;
        if (tick < state.weather()->lastAdvanceTick || tick < current->lastChangeTick)
            return CanonicalWorldMutationError::TickRegression;
        if (current->targetWeather == target)
            return state;
        const auto revision = current->revision.next();
        const auto transitionEnd = addTicks(tick, declaration->transitionDurationTicks);
        const auto nextSelection
            = transitionEnd ? addTicks(*transitionEnd, declaration->selectionIntervalTicks) : std::nullopt;
        if (!revision)
            return CanonicalWorldMutationError::RevisionExhausted;
        if (!transitionEnd || !nextSelection)
            return CanonicalWorldMutationError::ArithmeticOverflow;
        CanonicalWeatherState weather = *state.weather();
        auto found = std::ranges::find(weather.regions, region, &CanonicalWeatherRegionState::region);
        found->targetWeather = target;
        found->transitionStartTick = tick;
        found->transitionEndTick = target == found->currentWeather ? tick : *transitionEnd;
        found->nextSelectionTick
            = target == found->currentWeather ? *addTicks(tick, declaration->selectionIntervalTicks) : *nextSelection;
        found->revision = *revision;
        found->lastChangeTick = tick;
        weather.lastAdvanceTick = tick;
        auto result = CanonicalWorldState::create(state.time(), *state.weatherCatalog(), std::move(weather));
        return result ? CanonicalWorldMutationResult(std::move(*result))
                      : CanonicalWorldMutationResult(CanonicalWorldMutationError::InvalidState);
    }
    catch (...)
    {
        return CanonicalWorldMutationError::InvalidState;
    }

    CanonicalWorldMutationResult advanceCanonicalWeather(const CanonicalWorldState& state, ServerTick tick) noexcept
    try
    {
        if (state.weather() && !state.weather()->nativeEnvironment.empty())
            return CanonicalWorldMutationError::InvalidState;

        if (!state.weatherCatalog() || !state.weather())
            return state;
        if (tick < state.weather()->lastAdvanceTick)
            return CanonicalWorldMutationError::TickRegression;
        if (tick == state.weather()->lastAdvanceTick)
            return state;
        CanonicalWeatherState weather = *state.weather();
        auto random = Xoshiro256StarStar::restore(weather.randomState);
        for (std::size_t index = 0; index < weather.regions.size(); ++index)
        {
            auto& region = weather.regions[index];
            const auto& declaration = state.weatherCatalog()->regions()[index];
            if (region.currentWeather != region.targetWeather && tick >= region.transitionEndTick)
            {
                const auto revision = region.revision.next();
                if (!revision)
                    return CanonicalWorldMutationError::RevisionExhausted;
                region.currentWeather = region.targetWeather;
                region.transitionStartTick = tick;
                region.transitionEndTick = tick;
                region.revision = *revision;
                region.lastChangeTick = tick;
            }
            if (region.currentWeather == region.targetWeather && tick >= region.nextSelectionTick)
            {
                const auto selection = random.uniformBelow(declaration.eligibleWeather.size());
                const auto nextSelection = addTicks(tick, declaration.selectionIntervalTicks);
                if (!selection || !nextSelection)
                    return CanonicalWorldMutationError::ArithmeticOverflow;
                const WeatherId target = declaration.eligibleWeather[static_cast<std::size_t>(*selection)];
                region.nextSelectionTick = *nextSelection;
                const auto revision = region.revision.next();
                if (!revision)
                    return CanonicalWorldMutationError::RevisionExhausted;
                region.revision = *revision;
                region.lastChangeTick = tick;
                if (target != region.currentWeather)
                {
                    const auto transitionEnd = addTicks(tick, declaration.transitionDurationTicks);
                    const auto afterTransition
                        = transitionEnd ? addTicks(*transitionEnd, declaration.selectionIntervalTicks) : std::nullopt;
                    if (!transitionEnd || !afterTransition)
                        return CanonicalWorldMutationError::ArithmeticOverflow;
                    region.targetWeather = target;
                    region.transitionStartTick = tick;
                    region.transitionEndTick = *transitionEnd;
                    region.nextSelectionTick = *afterTransition;
                }
            }
        }
        weather.randomState = random.snapshot();
        weather.lastAdvanceTick = tick;
        auto result = CanonicalWorldState::create(state.time(), *state.weatherCatalog(), std::move(weather));
        return result ? CanonicalWorldMutationResult(std::move(*result))
                      : CanonicalWorldMutationResult(CanonicalWorldMutationError::InvalidState);
    }
    catch (...)
    {
        return CanonicalWorldMutationError::InvalidState;
    }

    CanonicalWorldMutationResult restoreCanonicalWorldState(const WeatherCatalog& expectedWeatherCatalog,
        CanonicalWorldTimeState time, const WeatherCatalog& restoredWeatherCatalog,
        CanonicalWeatherState weather) noexcept
    try
    {
        if (expectedWeatherCatalog != restoredWeatherCatalog)
            return CanonicalWorldMutationError::CatalogMismatch;
        auto result = CanonicalWorldState::create(time, expectedWeatherCatalog, std::move(weather));
        return result ? CanonicalWorldMutationResult(std::move(*result))
                      : CanonicalWorldMutationResult(CanonicalWorldMutationError::CatalogMismatch);
    }
    catch (...)
    {
        return CanonicalWorldMutationError::InvalidState;
    }
}
