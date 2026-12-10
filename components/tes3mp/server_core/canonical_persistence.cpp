#include <tes3mp/canonical_persistence.hpp>

#include <algorithm>
#include <bit>
#include <limits>
#include <type_traits>

namespace
{
    using namespace TES3MP;

    class Writer
    {
    public:
        template <class T>
        void fixed(T value)
        {
            using U = std::make_unsigned_t<T>;
            const U bits = static_cast<U>(value);
            for (std::size_t index = 0; index < sizeof(T); ++index)
                mBytes.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(bits >> (index * 8))));
        }
        void bytes(std::span<const std::byte> values) { mBytes.insert(mBytes.end(), values.begin(), values.end()); }
        std::vector<std::byte> take() { return std::move(mBytes); }
        const std::vector<std::byte>& view() const noexcept { return mBytes; }

    private:
        std::vector<std::byte> mBytes;
    };

    class Reader
    {
    public:
        explicit Reader(std::span<const std::byte> bytes) noexcept
            : mBytes(bytes)
        {
        }

        template <class T>
        std::optional<T> fixed() noexcept
        {
            using U = std::make_unsigned_t<T>;
            if (remaining() < sizeof(T))
                return std::nullopt;
            U value = 0;
            for (std::size_t index = 0; index < sizeof(T); ++index)
                value |= static_cast<U>(std::to_integer<std::uint8_t>(mBytes[mOffset++])) << (index * 8);
            return static_cast<T>(value);
        }

        std::optional<std::span<const std::byte>> bytes(std::size_t count) noexcept
        {
            if (count > remaining())
                return std::nullopt;
            auto result = mBytes.subspan(mOffset, count);
            mOffset += count;
            return result;
        }
        std::size_t remaining() const noexcept { return mBytes.size() - mOffset; }

    private:
        std::span<const std::byte> mBytes;
        std::size_t mOffset = 0;
    };

    template <class T>
    void writeStrong(Writer& writer, T value)
    {
        writer.fixed(value.value());
    }

    template <class T>
    std::optional<T> readStrong(Reader& reader) noexcept
    {
        const auto value = reader.fixed<std::uint64_t>();
        return value ? T::fromValue(*value) : std::nullopt;
    }

    void writeBool(Writer& writer, bool value)
    {
        writer.fixed(static_cast<std::uint8_t>(value));
    }

    bool readBool(Reader& reader, bool& value) noexcept
    {
        const auto raw = reader.fixed<std::uint8_t>();
        if (!raw || *raw > 1)
            return false;
        value = *raw != 0;
        return true;
    }

    void writeCell(Writer& writer, const CellId& cell)
    {
        writer.fixed(static_cast<std::uint8_t>(cell.kind()));
        if (const auto* interior = cell.asInterior())
        {
            writer.fixed(interior->cellSpace().value());
            writer.fixed(std::int32_t{ 0 });
            writer.fixed(std::int32_t{ 0 });
        }
        else
        {
            const auto& exterior = *cell.asExterior();
            writer.fixed(exterior.worldspace().value());
            writer.fixed(exterior.gridX());
            writer.fixed(exterior.gridY());
        }
    }

    void writePlayer(Writer& writer, const CanonicalPlayerEntityState& player)
    {
        writer.fixed(player.playerId().value());
        writer.fixed(player.entityId().value());
        writer.fixed(player.appearanceId().value());
        writeCell(writer, player.transform().cell());
        const auto position = player.transform().position();
        writer.fixed(position.x());
        writer.fixed(position.y());
        writer.fixed(position.z());
        const auto orientation = player.transform().orientation();
        writer.fixed(orientation.x().value());
        writer.fixed(orientation.y().value());
        writer.fixed(orientation.z().value());
        const auto velocity = player.linearVelocity();
        writer.fixed(velocity.x());
        writer.fixed(velocity.y());
        writer.fixed(velocity.z());
        writer.fixed(player.entityRevision().value());
        writer.fixed(player.authorityEpoch().value());
        writer.fixed(player.lastSpatialChangeTick().value());
        writer.fixed(static_cast<std::uint8_t>(player.locomotionMode()));
    }

    std::optional<CanonicalPlayerEntityState> readPlayer(Reader& reader) noexcept
    {
        const auto playerRaw = reader.fixed<std::uint64_t>();
        const auto entityRaw = reader.fixed<std::uint64_t>();
        const auto appearanceRaw = reader.fixed<std::uint64_t>();
        const auto kind = reader.fixed<std::uint8_t>();
        const auto spaceRaw = reader.fixed<std::uint64_t>();
        const auto gridX = reader.fixed<std::int32_t>();
        const auto gridY = reader.fixed<std::int32_t>();
        const auto x = reader.fixed<std::int64_t>();
        const auto y = reader.fixed<std::int64_t>();
        const auto z = reader.fixed<std::int64_t>();
        const auto ox = reader.fixed<std::uint32_t>();
        const auto oy = reader.fixed<std::uint32_t>();
        const auto oz = reader.fixed<std::uint32_t>();
        const auto vx = reader.fixed<std::int64_t>();
        const auto vy = reader.fixed<std::int64_t>();
        const auto vz = reader.fixed<std::int64_t>();
        const auto revisionRaw = reader.fixed<std::uint64_t>();
        const auto epochRaw = reader.fixed<std::uint64_t>();
        const auto tickRaw = reader.fixed<std::uint64_t>();
        const auto locomotion = reader.fixed<std::uint8_t>();
        if (!playerRaw || !entityRaw || !appearanceRaw || !kind || !spaceRaw || !gridX || !gridY || !x || !y || !z
            || !ox || !oy || !oz || !vx || !vy || !vz || !revisionRaw || !epochRaw || !tickRaw || !locomotion
            || *kind > 1 || *locomotion > static_cast<std::uint8_t>(LocomotionMode::Jump))
            return std::nullopt;
        const auto player = PlayerId::fromValue(*playerRaw);
        const auto entity = EntityId::fromValue(*entityRaw);
        const auto appearance = AppearanceId::fromValue(*appearanceRaw);
        const auto space = CellSpaceId::fromValue(*spaceRaw);
        const auto revision = EntityRevision::fromValue(*revisionRaw);
        const auto epoch = AuthorityEpoch::fromValue(*epochRaw);
        const auto tick = ServerTick::fromValue(*tickRaw);
        if (!player || !entity || !appearance || !space || !revision || !epoch || !tick)
            return std::nullopt;
        const CellId cell = *kind == 0 ? CellId::interior(*space) : CellId::exterior(*space, *gridX, *gridY);
        return CanonicalPlayerEntityState(*player, *entity, *appearance,
            Transform(cell, Position3(*x, *y, *z),
                Orientation3(Turn32::fromValue(*ox), Turn32::fromValue(*oy), Turn32::fromValue(*oz))),
            LinearVelocity3(*vx, *vy, *vz), *revision, *epoch, *tick, static_cast<LocomotionMode>(*locomotion));
    }

    void writeWorld(Writer& writer, const CanonicalWorldState& world)
    {
        const auto& time = world.time();
        writer.fixed(time.day);
        writer.fixed(time.month);
        writer.fixed(time.year);
        writer.fixed(time.millisecondsSinceMidnight);
        writer.fixed(time.timeScaleUnits);
        writer.fixed(time.subMillisecondRemainder);
        writeStrong(writer, time.revision);
        writeStrong(writer, time.lastChangeTick);
        writeStrong(writer, time.lastAdvanceTick);
        writeBool(writer, time.daysPassed.has_value());
        if (time.daysPassed)
            writer.fixed(*time.daysPassed);

        const bool hasWeather = world.weatherCatalog().has_value() && world.weather().has_value();
        writeBool(writer, hasWeather);
        if (!hasWeather)
            return;

        const auto& catalog = *world.weatherCatalog();
        const auto& weather = *world.weather();
        writer.bytes(catalog.manifest().bytes());
        writer.fixed(static_cast<std::uint32_t>(catalog.weather().size()));
        for (const auto id : catalog.weather())
            writeStrong(writer, id);
        writer.fixed(static_cast<std::uint32_t>(catalog.regions().size()));
        for (const auto& region : catalog.regions())
        {
            writeStrong(writer, region.id);
            writeStrong(writer, region.initialWeather);
            writer.fixed(region.selectionIntervalTicks);
            writer.fixed(region.transitionDurationTicks);
            writer.fixed(static_cast<std::uint32_t>(region.eligibleWeather.size()));
            for (const auto eligible : region.eligibleWeather)
                writeStrong(writer, eligible);
        }
        for (const auto word : weather.randomState.words())
            writer.fixed(word);
        writeStrong(writer, weather.lastAdvanceTick);
        writer.fixed(static_cast<std::uint32_t>(weather.regions.size()));
        for (const auto& region : weather.regions)
        {
            writeStrong(writer, region.region);
            writeStrong(writer, region.currentWeather);
            writeStrong(writer, region.targetWeather);
            writeStrong(writer, region.transitionStartTick);
            writeStrong(writer, region.transitionEndTick);
            writeStrong(writer, region.nextSelectionTick);
            writeStrong(writer, region.revision);
            writeStrong(writer, region.lastChangeTick);
        }
        writer.fixed(static_cast<std::uint32_t>(weather.nativeEnvironment.size()));
        writer.bytes(weather.nativeEnvironment);
    }

    std::optional<CanonicalWorldState> readWorld(Reader& reader) noexcept
    {
        const auto day = reader.fixed<std::uint8_t>();
        const auto month = reader.fixed<std::uint8_t>();
        const auto year = reader.fixed<std::int32_t>();
        const auto milliseconds = reader.fixed<std::uint32_t>();
        const auto scale = reader.fixed<std::uint32_t>();
        const auto remainder = reader.fixed<std::uint16_t>();
        const auto revision = readStrong<WorldTimeRevision>(reader);
        const auto lastChange = readStrong<ServerTick>(reader);
        const auto lastAdvance = readStrong<ServerTick>(reader);
        bool hasDaysPassed = false;
        if (!day || !month || !year || !milliseconds || !scale || !remainder || !revision || !lastChange || !lastAdvance
            || !readBool(reader, hasDaysPassed))
            return std::nullopt;
        std::optional<std::uint32_t> daysPassed;
        if (hasDaysPassed)
        {
            daysPassed = reader.fixed<std::uint32_t>();
            if (!daysPassed)
                return std::nullopt;
        }
        const CanonicalWorldTimeState time{
            *day, *month, *year, *milliseconds, *scale, *remainder, *revision, *lastChange, *lastAdvance, daysPassed
        };

        bool hasWeather = false;
        if (!readBool(reader, hasWeather))
            return std::nullopt;
        if (!hasWeather)
            return CanonicalWorldState::create(time);

        const auto weatherManifestBytes = reader.bytes(ContentManifestIdBytes);
        const auto weatherCount = reader.fixed<std::uint32_t>();
        if (!weatherManifestBytes || !weatherCount || *weatherCount == 0 || *weatherCount > MaximumWeatherIdentities)
            return std::nullopt;
        const auto weatherManifest = ContentManifestId::fromBytes(*weatherManifestBytes);
        if (!weatherManifest)
            return std::nullopt;
        std::vector<WeatherId> weatherIds;
        weatherIds.reserve(*weatherCount);
        for (std::uint32_t index = 0; index < *weatherCount; ++index)
        {
            const auto id = readStrong<WeatherId>(reader);
            if (!id)
                return std::nullopt;
            weatherIds.push_back(*id);
        }
        const auto weatherRegionCount = reader.fixed<std::uint32_t>();
        if (!weatherRegionCount || *weatherRegionCount == 0 || *weatherRegionCount > MaximumWeatherRegions)
            return std::nullopt;
        std::vector<WeatherRegionCatalogEntry> weatherRegions;
        weatherRegions.reserve(*weatherRegionCount);
        std::size_t totalEligibility = 0;
        for (std::uint32_t index = 0; index < *weatherRegionCount; ++index)
        {
            const auto id = readStrong<WeatherRegionId>(reader);
            const auto initial = readStrong<WeatherId>(reader);
            const auto interval = reader.fixed<std::uint64_t>();
            const auto transition = reader.fixed<std::uint64_t>();
            const auto eligibleCount = reader.fixed<std::uint32_t>();
            if (!id || !initial || !interval || !transition || !eligibleCount || *eligibleCount == 0
                || *eligibleCount > MaximumWeatherEligibilityEntries - totalEligibility)
                return std::nullopt;
            totalEligibility += *eligibleCount;
            WeatherRegionCatalogEntry region{ *id, *initial, *interval, *transition, {} };
            region.eligibleWeather.reserve(*eligibleCount);
            for (std::uint32_t weatherIndex = 0; weatherIndex < *eligibleCount; ++weatherIndex)
            {
                const auto weather = readStrong<WeatherId>(reader);
                if (!weather)
                    return std::nullopt;
                region.eligibleWeather.push_back(*weather);
            }
            weatherRegions.push_back(std::move(region));
        }
        auto weatherCatalog = WeatherCatalog::create(*weatherManifest, weatherIds, weatherRegions);
        std::array<std::uint64_t, 4> randomWords{};
        for (auto& word : randomWords)
        {
            const auto value = reader.fixed<std::uint64_t>();
            if (!value)
                return std::nullopt;
            word = *value;
        }
        const auto random = RandomStateV1::fromWords(randomWords[0], randomWords[1], randomWords[2], randomWords[3]);
        const auto weatherLastAdvance = readStrong<ServerTick>(reader);
        const auto stateCount = reader.fixed<std::uint32_t>();
        if (!weatherCatalog || !random || !weatherLastAdvance || !stateCount || *stateCount != *weatherRegionCount)
            return std::nullopt;
        CanonicalWeatherState weatherState{ {}, *random, *weatherLastAdvance };
        weatherState.regions.reserve(*stateCount);
        for (std::uint32_t index = 0; index < *stateCount; ++index)
        {
            const auto region = readStrong<WeatherRegionId>(reader);
            const auto current = readStrong<WeatherId>(reader);
            const auto target = readStrong<WeatherId>(reader);
            const auto transitionStart = readStrong<ServerTick>(reader);
            const auto transitionEnd = readStrong<ServerTick>(reader);
            const auto nextSelection = readStrong<ServerTick>(reader);
            const auto weatherRevision = readStrong<WeatherRevision>(reader);
            const auto weatherLastChange = readStrong<ServerTick>(reader);
            if (!region || !current || !target || !transitionStart || !transitionEnd || !nextSelection
                || !weatherRevision || !weatherLastChange)
                return std::nullopt;
            weatherState.regions.push_back({ *region, *current, *target, *transitionStart, *transitionEnd,
                *nextSelection, *weatherRevision, *weatherLastChange });
        }
        const auto nativeEnvSize = reader.fixed<std::uint32_t>();
        if (!nativeEnvSize || *nativeEnvSize > MaximumNativeEnvironmentBytes)
            return std::nullopt;
        if (*nativeEnvSize > 0)
        {
            const auto bytes = reader.bytes(*nativeEnvSize);
            if (!bytes)
                return std::nullopt;
            weatherState.nativeEnvironment.assign(bytes->begin(), bytes->end());
        }
        return CanonicalWorldState::create(time, std::move(*weatherCatalog), std::move(weatherState));
    }

    void writeDomains(
        Writer& writer, const std::optional<CanonicalWorldState>& world, std::span<const std::byte> nativeInventory)
    {
        writeBool(writer, world.has_value());
        if (world)
            writeWorld(writer, *world);
        writer.fixed(static_cast<std::uint32_t>(nativeInventory.size()));
        writer.bytes(nativeInventory);
    }

    bool readDomains(
        Reader& reader, std::optional<CanonicalWorldState>& world, std::vector<std::byte>& nativeInventory) noexcept
    {
        bool present = false;
        if (!readBool(reader, present))
            return false;
        if (present)
        {
            auto value = readWorld(reader);
            if (!value)
                return false;
            world = std::move(*value);
        }
        const auto size = reader.fixed<std::uint32_t>();
        if (!size || *size > MaximumNativeInventoryImageBytes)
            return false;
        const auto image = reader.bytes(*size);
        if (!image)
            return false;
        nativeInventory.assign(image->begin(), image->end());
        return true;
    }

    void writeOrder(Writer& writer, DurableCommandOrder order)
    {
        writer.fixed(static_cast<std::uint8_t>(order.source));
        for (const auto field : order.fields)
            writer.fixed(field);
        writer.fixed(order.disposition);
    }

    std::optional<DurableCommandOrder> readOrder(Reader& reader) noexcept
    {
        DurableCommandOrder result;
        const auto source = reader.fixed<std::uint8_t>();
        if (!source || *source > static_cast<std::uint8_t>(DurableCommandSource::Client))
            return std::nullopt;
        result.source = static_cast<DurableCommandSource>(*source);
        for (auto& field : result.fields)
        {
            const auto value = reader.fixed<std::uint64_t>();
            if (!value)
                return std::nullopt;
            field = *value;
        }
        const auto disposition = reader.fixed<std::uint8_t>();
        if (!disposition)
            return std::nullopt;
        result.disposition = *disposition;
        return result;
    }

    std::vector<std::byte> transactionMaterial(CanonicalStateVersion stateVersion, CanonicalRevision revision,
        ServerTick tick, CanonicalChecksum previous, CanonicalChecksum canonical,
        std::span<const CanonicalPlayerEntityState> players, std::span<const DurableCommandOrder> commands,
        const std::optional<CanonicalWorldState>& world, std::span<const std::byte> nativeInventory)
    {
        Writer writer;
        writer.fixed(stateVersion.value());
        writer.fixed(revision.value());
        writer.fixed(tick.value());
        writer.fixed(previous.value());
        writer.fixed(canonical.value());
        writer.fixed(static_cast<std::uint32_t>(players.size()));
        for (const auto& player : players)
            writePlayer(writer, player);
        writeDomains(writer, world, nativeInventory);
        writer.fixed(static_cast<std::uint32_t>(commands.size()));
        for (const auto order : commands)
            writeOrder(writer, order);
        return writer.take();
    }

    bool validOrders(std::span<const DurableCommandOrder> commands) noexcept
    {
        std::optional<std::array<std::uint64_t, 9>> priorClient;
        for (const auto& command : commands)
        {
            if (command.source != DurableCommandSource::Client
                || command.disposition > static_cast<std::uint8_t>(CommandDisposition::WaitRestRejected)
                || command.fields[1] == 0 || command.fields[2] == 0 || command.fields[3] == 0
                || command.fields[4] == 0 || command.fields[5] == 0
                || (priorClient && command.fields <= *priorClient))
                return false;
            priorClient = command.fields;
        }
        return true;
    }
}

namespace TES3MP
{
    std::optional<ServerConfigurationId> ServerConfigurationId::fromBytes(std::span<const std::byte> bytes) noexcept
    {
        if (bytes.size() != 32 || std::ranges::all_of(bytes, [](std::byte value) { return value == std::byte{}; }))
            return std::nullopt;
        std::array<std::byte, 32> result{};
        std::ranges::copy(bytes, result.begin());
        return ServerConfigurationId(result);
    }

    std::optional<CanonicalPersistenceIdentity> CanonicalPersistenceIdentity::create(ContentManifestId content,
        ServerConfigurationId configuration, std::span<const PersistenceSeed> seeds) noexcept
    try
    {
        if (seeds.size() > MaximumPersistenceSeeds)
            return std::nullopt;
        for (std::size_t index = 0; index < seeds.size(); ++index)
            if (seeds[index].domain == 0
                || std::ranges::all_of(seeds[index].words, [](auto value) { return value == 0; })
                || (index != 0 && seeds[index - 1].domain >= seeds[index].domain))
                return std::nullopt;
        return CanonicalPersistenceIdentity(
            content, configuration, std::vector<PersistenceSeed>(seeds.begin(), seeds.end()));
    }
    catch (...)
    {
        return std::nullopt;
    }

    CanonicalChecksum canonicalDurableStateChecksumV1(CanonicalStateVersion stateVersion, ServerTick checkpointTick,
        std::span<const CanonicalPlayerEntityState> players, const std::optional<CanonicalWorldState>& world,
        std::span<const std::byte> nativeInventory) noexcept
    try
    {
        if (nativeInventory.size() > MaximumNativeInventoryImageBytes)
            return CanonicalChecksum(0);
        Writer writer;
        writer.fixed(stateVersion.value());
        writer.fixed(checkpointTick.value());
        writer.fixed(static_cast<std::uint32_t>(players.size()));
        for (const auto& player : players)
            writePlayer(writer, player);
        writeDomains(writer, world, nativeInventory);
        const auto& bytes = writer.view();
        return crc64Ecma182({ reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size() });
    }
    catch (...)
    {
        return CanonicalChecksum(0);
    }

    std::optional<CanonicalDurableTick> CanonicalDurableTick::create(CanonicalStateVersion stateVersion,
        CanonicalRevision canonicalRevision, ServerTick checkpointTick,
        std::span<const CanonicalPlayerEntityState> players, std::span<const DurableCommandOrder> commands,
        CanonicalChecksum previousTransactionChecksum, const CanonicalWorldState* world,
        std::span<const std::byte> nativeInventory) noexcept
    {
        if (nativeInventory.size() > MaximumNativeInventoryImageBytes)
            return std::nullopt;
        return create(stateVersion, canonicalRevision, checkpointTick, players, commands, previousTransactionChecksum,
            world ? std::optional<CanonicalWorldState>(*world) : std::nullopt, nativeInventory);
    }

    std::optional<CanonicalDurableTick> CanonicalDurableTick::create(CanonicalStateVersion stateVersion,
        CanonicalRevision canonicalRevision, ServerTick checkpointTick,
        std::span<const CanonicalPlayerEntityState> players, std::span<const DurableCommandOrder> commands,
        CanonicalChecksum previousTransactionChecksum, std::optional<CanonicalWorldState> world,
        std::span<const std::byte> nativeInventory) noexcept
    try
    {
        if (nativeInventory.size() > MaximumNativeInventoryImageBytes
            || players.size() > MaximumCanonicalPlayerEntities || commands.size() > MaximumPersistenceCommandsPerTick
            || !validOrders(commands)
            || std::ranges::any_of(players,
                [checkpointTick](const auto& player) { return player.lastSpatialChangeTick() > checkpointTick; })
            || std::ranges::any_of(commands,
                [checkpointTick](const auto& command) { return command.fields[0] != checkpointTick.value(); }))
            return std::nullopt;
        auto candidate = createCanonicalServerState(players, {});
        if (!std::holds_alternative<CanonicalServerState>(candidate))
            return std::nullopt;
        if (world
            && (world->time().lastAdvanceTick > checkpointTick || world->time().lastChangeTick > checkpointTick
                || (world->weather()
                    && (world->weather()->lastAdvanceTick != world->time().lastAdvanceTick
                        || world->weather()->lastAdvanceTick > checkpointTick))))
            return std::nullopt;
        const auto canonical
            = canonicalDurableStateChecksumV1(stateVersion, checkpointTick, players, world, nativeInventory);
        auto material = transactionMaterial(stateVersion, canonicalRevision, checkpointTick,
            previousTransactionChecksum, canonical, players, commands, world, nativeInventory);
        if (material.size() + sizeof(std::uint64_t) > MaximumPersistenceRecordBytes)
            return std::nullopt;
        const auto transaction
            = crc64Ecma182({ reinterpret_cast<const std::uint8_t*>(material.data()), material.size() });
        return CanonicalDurableTick(stateVersion, canonicalRevision, checkpointTick, previousTransactionChecksum,
            canonical, transaction, std::vector<CanonicalPlayerEntityState>(players.begin(), players.end()),
            std::vector<DurableCommandOrder>(commands.begin(), commands.end()), std::move(world),
            std::vector<std::byte>(nativeInventory.begin(), nativeInventory.end()));
    }
    catch (...)
    {
        return std::nullopt;
    }

    std::optional<CanonicalDurablePrefix> CanonicalDurablePrefix::create(
        CanonicalPersistenceIdentity identity, std::vector<CanonicalDurableTick> transactions) noexcept
    try
    {
        if (transactions.size() > MaximumPersistenceTransactions)
            return std::nullopt;
        CanonicalChecksum prior(0);
        std::optional<ServerTick> priorTick;
        CanonicalStateVersion priorVersion = CanonicalStateVersion::initial();
        CanonicalRevision priorRevision = CanonicalRevision::initial();
        bool nativeStarted = false;
        for (const auto& transaction : transactions)
        {
            if (transaction.previousTransactionChecksum() != prior
                || (priorTick && transaction.checkpointTick() < *priorTick) || transaction.stateVersion() < priorVersion
                || transaction.canonicalRevision() < priorRevision
                || (nativeStarted && transaction.nativeInventory().empty()))
                return std::nullopt;
            prior = transaction.transactionChecksum();
            priorTick = transaction.checkpointTick();
            priorVersion = transaction.stateVersion();
            priorRevision = transaction.canonicalRevision();
            nativeStarted = !transaction.nativeInventory().empty();
        }
        return CanonicalDurablePrefix(std::move(identity), std::move(transactions));
    }
    catch (...)
    {
        return std::nullopt;
    }

    std::vector<std::byte> encodeCanonicalDurablePrefixV2(const CanonicalDurablePrefix& prefix)
    {
        Writer writer;
        constexpr std::array magic{ std::byte{ 'T' }, std::byte{ '3' }, std::byte{ 'P' }, std::byte{ 'E' },
            std::byte{ 'R' }, std::byte{ 'S' }, std::byte{ 'I' }, std::byte{ 'S' } };
        writer.bytes(magic);
        writer.fixed(CanonicalPersistenceFormatVersion);
        writer.bytes(prefix.identity().contentManifest().bytes());
        writer.bytes(prefix.identity().serverConfiguration().bytes());
        writer.fixed(static_cast<std::uint32_t>(prefix.identity().seeds().size()));
        for (const auto& seed : prefix.identity().seeds())
        {
            writer.fixed(seed.domain);
            for (const auto word : seed.words)
                writer.fixed(word);
        }
        writer.fixed(static_cast<std::uint32_t>(prefix.transactions().size()));
        for (const auto& transaction : prefix.transactions())
        {
            auto material = transactionMaterial(transaction.stateVersion(), transaction.canonicalRevision(),
                transaction.checkpointTick(), transaction.previousTransactionChecksum(),
                transaction.canonicalChecksum(), transaction.players(), transaction.commands(), transaction.world(),
                transaction.nativeInventory());
            writer.fixed(static_cast<std::uint32_t>(material.size() + sizeof(std::uint64_t)));
            writer.fixed(transaction.transactionChecksum().value());
            writer.bytes(material);
        }
        const auto checksum
            = crc64Ecma182({ reinterpret_cast<const std::uint8_t*>(writer.view().data()), writer.view().size() });
        writer.fixed(checksum.value());
        return writer.take();
    }

    CanonicalPersistenceDecodeResult decodeCanonicalDurablePrefix(
        std::span<const std::byte> bytes, const CanonicalPersistenceIdentity& expected) noexcept
    try
    {
        if (bytes.size() > MaximumPersistenceFileBytes)
            return CanonicalPersistenceDecodeError::TooLarge;
        if (bytes.size() < 8 + 2 + 32 + 32 + 4 + 4 + 8)
            return CanonicalPersistenceDecodeError::Truncated;
        const auto storedFileChecksumBytes = bytes.last(sizeof(std::uint64_t));
        Reader checksumReader(storedFileChecksumBytes);
        const auto storedFileChecksum = checksumReader.fixed<std::uint64_t>();
        const auto calculatedFileChecksum = crc64Ecma182(
            { reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size() - sizeof(std::uint64_t) });
        if (!storedFileChecksum || *storedFileChecksum != calculatedFileChecksum.value())
            return CanonicalPersistenceDecodeError::Corrupted;
        Reader reader(bytes.first(bytes.size() - sizeof(std::uint64_t)));
        constexpr std::array magic{ std::byte{ 'T' }, std::byte{ '3' }, std::byte{ 'P' }, std::byte{ 'E' },
            std::byte{ 'R' }, std::byte{ 'S' }, std::byte{ 'I' }, std::byte{ 'S' } };
        const auto foundMagic = reader.bytes(magic.size());
        if (!foundMagic || !std::ranges::equal(*foundMagic, magic))
            return CanonicalPersistenceDecodeError::Malformed;
        const auto version = reader.fixed<std::uint16_t>();
        if (!version)
            return CanonicalPersistenceDecodeError::Truncated;
        if (*version != CanonicalPersistenceFormatVersion)
            return CanonicalPersistenceDecodeError::UnsupportedVersion;
        const auto manifestBytes = reader.bytes(ContentManifestIdBytes);
        const auto configuration = reader.bytes(32);
        const auto seedCount = reader.fixed<std::uint32_t>();
        if (!manifestBytes || !configuration || !seedCount || *seedCount > MaximumPersistenceSeeds)
            return CanonicalPersistenceDecodeError::Malformed;
        const auto manifest = ContentManifestId::fromBytes(*manifestBytes);
        const auto configurationId = ServerConfigurationId::fromBytes(*configuration);
        std::vector<PersistenceSeed> seeds;
        seeds.reserve(*seedCount);
        for (std::uint32_t index = 0; index < *seedCount; ++index)
        {
            PersistenceSeed seed;
            const auto domain = reader.fixed<std::uint64_t>();
            if (!domain)
                return CanonicalPersistenceDecodeError::Truncated;
            seed.domain = *domain;
            for (auto& word : seed.words)
            {
                const auto value = reader.fixed<std::uint64_t>();
                if (!value)
                    return CanonicalPersistenceDecodeError::Truncated;
                word = *value;
            }
            seeds.push_back(seed);
        }
        if (!manifest || !configurationId)
            return CanonicalPersistenceDecodeError::Malformed;
        auto identity = CanonicalPersistenceIdentity::create(*manifest, *configurationId, seeds);
        if (!identity)
            return CanonicalPersistenceDecodeError::Malformed;
        if (*identity != expected)
            return CanonicalPersistenceDecodeError::IdentityMismatch;
        const auto transactionCount = reader.fixed<std::uint32_t>();
        if (!transactionCount || *transactionCount > MaximumPersistenceTransactions)
            return CanonicalPersistenceDecodeError::Malformed;
        std::vector<CanonicalDurableTick> transactions;
        transactions.reserve(*transactionCount);
        for (std::uint32_t index = 0; index < *transactionCount; ++index)
        {
            const auto recordLength = reader.fixed<std::uint32_t>();
            if (!recordLength || *recordLength < sizeof(std::uint64_t) || *recordLength > MaximumPersistenceRecordBytes)
                return CanonicalPersistenceDecodeError::Malformed;
            const auto record = reader.bytes(*recordLength);
            if (!record)
                return CanonicalPersistenceDecodeError::Truncated;
            Reader recordReader(*record);
            const auto storedChecksum = recordReader.fixed<std::uint64_t>();
            const auto stateVersionRaw = recordReader.fixed<std::uint64_t>();
            const auto revisionRaw = recordReader.fixed<std::uint64_t>();
            const auto tickRaw = recordReader.fixed<std::uint64_t>();
            const auto previousRaw = recordReader.fixed<std::uint64_t>();
            const auto canonicalRaw = recordReader.fixed<std::uint64_t>();
            const auto playerCount = recordReader.fixed<std::uint32_t>();
            if (!storedChecksum || !stateVersionRaw || !revisionRaw || !tickRaw || !previousRaw || !canonicalRaw
                || !playerCount || *playerCount > MaximumCanonicalPlayerEntities)
                return CanonicalPersistenceDecodeError::Malformed;
            std::vector<CanonicalPlayerEntityState> players;
            players.reserve(*playerCount);
            for (std::uint32_t playerIndex = 0; playerIndex < *playerCount; ++playerIndex)
            {
                auto player = readPlayer(recordReader);
                if (!player)
                    return CanonicalPersistenceDecodeError::Malformed;
                players.push_back(*player);
            }
            std::optional<CanonicalWorldState> world;
            std::vector<std::byte> nativeInventory;
            if (!readDomains(recordReader, world, nativeInventory))
                return CanonicalPersistenceDecodeError::Malformed;
            const auto commandCount = recordReader.fixed<std::uint32_t>();
            if (!commandCount || *commandCount > MaximumPersistenceCommandsPerTick)
                return CanonicalPersistenceDecodeError::Malformed;
            std::vector<DurableCommandOrder> commands;
            commands.reserve(*commandCount);
            for (std::uint32_t commandIndex = 0; commandIndex < *commandCount; ++commandIndex)
            {
                auto command = readOrder(recordReader);
                if (!command)
                    return CanonicalPersistenceDecodeError::Malformed;
                commands.push_back(*command);
            }
            const auto stateVersion = CanonicalStateVersion::fromValue(*stateVersionRaw);
            const auto revision = CanonicalRevision::fromValue(*revisionRaw);
            const auto tick = ServerTick::fromValue(*tickRaw);
            if (!stateVersion || !revision || !tick || recordReader.remaining() != 0)
                return CanonicalPersistenceDecodeError::Malformed;
            auto transaction = CanonicalDurableTick::create(*stateVersion, *revision, *tick, players, commands,
                CanonicalChecksum(*previousRaw), std::move(world), nativeInventory);
            if (!transaction || transaction->canonicalChecksum().value() != *canonicalRaw
                || transaction->transactionChecksum().value() != *storedChecksum)
                return CanonicalPersistenceDecodeError::Corrupted;
            transactions.push_back(std::move(*transaction));
        }
        if (reader.remaining() != 0)
            return CanonicalPersistenceDecodeError::Malformed;
        auto prefix = CanonicalDurablePrefix::create(std::move(*identity), std::move(transactions));
        return prefix ? CanonicalPersistenceDecodeResult(std::move(*prefix))
                      : CanonicalPersistenceDecodeResult(CanonicalPersistenceDecodeError::Corrupted);
    }
    catch (...)
    {
        return CanonicalPersistenceDecodeError::Malformed;
    }

    bool replayCanonicalDurablePrefix(const CanonicalDurablePrefix& prefix, CanonicalReplayStep step) noexcept
    try
    {
        if (!step)
            return false;
        const auto* checkpoint = prefix.checkpoint();
        if (!checkpoint)
            return true;
        auto currentResult = createCanonicalServerState(checkpoint->players(), {});
        auto* checkpointPlayers = std::get_if<CanonicalServerState>(&currentResult);
        if (!checkpointPlayers
            || canonicalDurableStateChecksumV1(checkpoint->stateVersion(), checkpoint->checkpointTick(),
                   checkpoint->players(), checkpoint->world(), checkpoint->nativeInventory())
                != checkpoint->canonicalChecksum())
            return false;
        CanonicalReplayState state{ std::move(*checkpointPlayers), checkpoint->world(),
            { checkpoint->nativeInventory().begin(), checkpoint->nativeInventory().end() } };
        for (const auto& transaction : prefix.journal())
        {
            auto replayed = step(state, transaction.commands(), transaction.checkpointTick());
            auto* next = std::get_if<CanonicalReplayState>(&replayed);
            if (!next || !next->players.activeSessions().empty()
                || canonicalDurableStateChecksumV1(transaction.stateVersion(), transaction.checkpointTick(),
                       next->players.players(), next->world, next->nativeInventory)
                    != transaction.canonicalChecksum())
                return false;
            state = std::move(*next);
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}
