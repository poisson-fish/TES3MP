#include <tes3mp/content_identity.hpp>

#include <algorithm>
#include <charconv>

namespace TES3MP
{
    namespace
    {
        template <class T>
        std::optional<T> decimal(std::string_view value)
        {
            T result{};
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
            if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
                return std::nullopt;
            return result;
        }
    }

    std::optional<ContentManifest> ContentManifest::createOpenWorld(ContentManifestId id,
        CellSpaceId exteriorWorldspace, AppearanceId defaultAppearance, MovementProfile movementProfile) noexcept
    {
        if (exteriorWorldspace.value() == defaultAppearance.value()
            || isDerivedInteriorCellSpace(exteriorWorldspace)
            || (defaultAppearance.value() & DerivedInteriorCellSpaceMask) == DerivedInteriorCellSpaceTag)
            return std::nullopt;
        return ContentManifest(id, exteriorWorldspace, defaultAppearance, movementProfile);
    }

    bool ContentManifest::contains(const CellId& cell) const noexcept
    {
        if (const auto* exterior = cell.asExterior())
        {
            return exterior->worldspace() == mExteriorWorldspace
                && exterior->gridX() >= MinimumOpenWorldExteriorGrid
                && exterior->gridX() <= MaximumOpenWorldExteriorGrid
                && exterior->gridY() >= MinimumOpenWorldExteriorGrid
                && exterior->gridY() <= MaximumOpenWorldExteriorGrid;
        }
        if (const auto* interior = cell.asInterior())
            return isDerivedInteriorCellSpace(interior->cellSpace());
        return false;
    }

    std::optional<CellSpaceKind> ContentManifest::kind(CellSpaceId id) const noexcept
    {
        if (id == mExteriorWorldspace)
            return CellSpaceKind::Exterior;
        if (isDerivedInteriorCellSpace(id))
            return CellSpaceKind::Interior;
        return std::nullopt;
    }

    std::optional<ContentManifestId> ContentManifestId::fromBytes(std::span<const std::byte> bytes) noexcept
    {
        if (bytes.size() != ContentManifestIdBytes
            || std::all_of(bytes.begin(), bytes.end(), [](std::byte value) { return value == std::byte{}; }))
            return std::nullopt;
        std::array<std::byte, ContentManifestIdBytes> result{};
        std::copy(bytes.begin(), bytes.end(), result.begin());
        return ContentManifestId(result);
    }

    std::optional<ContentManifestId> ContentManifestId::fromHex(std::string_view hex) noexcept
    {
        if (hex.size() != ContentManifestIdBytes * 2)
            return std::nullopt;
        const auto nibble = [](char value) -> std::optional<std::uint8_t> {
            if (value >= '0' && value <= '9') return static_cast<std::uint8_t>(value - '0');
            if (value >= 'a' && value <= 'f') return static_cast<std::uint8_t>(value - 'a' + 10);
            if (value >= 'A' && value <= 'F') return static_cast<std::uint8_t>(value - 'A' + 10);
            return std::nullopt;
        };
        std::array<std::byte, ContentManifestIdBytes> result{};
        for (std::size_t index = 0; index < result.size(); ++index)
        {
            const auto high = nibble(hex[index * 2]);
            const auto low = nibble(hex[index * 2 + 1]);
            if (!high || !low)
                return std::nullopt;
            result[index] = static_cast<std::byte>((*high << 4u) | *low);
        }
        return fromBytes(result);
    }

    ContentManifestId testContentManifestId() noexcept
    {
        std::array<std::byte, ContentManifestIdBytes> bytes{};
        for (std::size_t index = 0; index < bytes.size(); ++index)
            bytes[index] = static_cast<std::byte>(index + 1);
        return *ContentManifestId::fromBytes(bytes);
    }

    ContentManifest testContentManifest() noexcept
    {
        return *ContentManifest::createOpenWorld(
            testContentManifestId(), *CellSpaceId::fromValue(8), *AppearanceId::fromValue(1), testMovementProfile());
    }

    std::optional<CellId> parseCellId(std::string_view value) noexcept
    {
        if (value.starts_with("interior:"))
        {
            const auto space = decimal<std::uint64_t>(value.substr(9));
            if (!space) return std::nullopt;
            const auto id = CellSpaceId::fromValue(*space);
            return id ? std::optional(CellId::interior(*id)) : std::nullopt;
        }
        if (value.starts_with("exterior:"))
        {
            const auto rest = value.substr(9);
            const auto first = rest.find(':');
            const auto second = first == std::string_view::npos ? std::string_view::npos : rest.find(':', first + 1);
            if (first == std::string_view::npos || second == std::string_view::npos
                || rest.find(':', second + 1) != std::string_view::npos)
                return std::nullopt;
            const auto space = decimal<std::uint64_t>(rest.substr(0, first));
            const auto x = decimal<std::int32_t>(rest.substr(first + 1, second - first - 1));
            const auto y = decimal<std::int32_t>(rest.substr(second + 1));
            if (!space || !x || !y) return std::nullopt;
            const auto id = CellSpaceId::fromValue(*space);
            return id ? std::optional(CellId::exterior(*id, *x, *y)) : std::nullopt;
        }
        return std::nullopt;
    }

    std::optional<MovementProfile> parseMovementProfile(std::string_view value) noexcept
    {
        constexpr std::array<std::string_view, 4> names{ "sneak", "walk", "run", "jump" };
        std::array<std::uint64_t, names.size()> speeds{};
        std::size_t begin = 0;
        for (std::size_t index = 0; index < names.size(); ++index)
        {
            const auto end = value.find(';', begin);
            const auto entry = value.substr(begin, end == std::string_view::npos ? value.size() - begin : end - begin);
            const auto colon = entry.find(':');
            if (colon == std::string_view::npos || entry.substr(0, colon) != names[index]
                || entry.find(':', colon + 1) != std::string_view::npos)
                return std::nullopt;
            const auto speed = decimal<std::uint64_t>(entry.substr(colon + 1));
            if (!speed) return std::nullopt;
            speeds[index] = *speed;
            if (index + 1 == names.size())
            {
                if (end != std::string_view::npos) return std::nullopt;
            }
            else
            {
                if (end == std::string_view::npos) return std::nullopt;
                begin = end + 1;
            }
        }
        return MovementProfile::create(speeds[0], speeds[1], speeds[2], speeds[3]);
    }
}
