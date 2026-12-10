#ifndef TES3MP_CONTENT_IDENTITY_HPP
#define TES3MP_CONTENT_IDENTITY_HPP

#include "movement_policy.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace TES3MP
{
    inline constexpr std::size_t ContentManifestIdBytes = 32;
    inline constexpr std::uint64_t DerivedInteriorCellSpaceMask = 0xc000000000000000ull;
    inline constexpr std::uint64_t DerivedInteriorCellSpaceTag = 0x8000000000000000ull;
    inline constexpr std::int32_t MinimumOpenWorldExteriorGrid = -32768;
    inline constexpr std::int32_t MaximumOpenWorldExteriorGrid = 32767;

    constexpr bool isDerivedInteriorCellSpace(CellSpaceId id) noexcept
    {
        return (id.value() & DerivedInteriorCellSpaceMask) == DerivedInteriorCellSpaceTag;
    }

    enum class CellSpaceKind : std::uint8_t
    {
        Interior = 0,
        Exterior = 1,
    };

    class ContentManifestId
    {
    public:
        static std::optional<ContentManifestId> fromBytes(std::span<const std::byte> bytes) noexcept;
        static std::optional<ContentManifestId> fromHex(std::string_view hex) noexcept;

        constexpr std::span<const std::byte, ContentManifestIdBytes> bytes() const noexcept { return mBytes; }
        friend constexpr bool operator==(ContentManifestId, ContentManifestId) noexcept = default;
        friend constexpr auto operator<=>(ContentManifestId, ContentManifestId) noexcept = default;

    private:
        explicit constexpr ContentManifestId(
            std::array<std::byte, ContentManifestIdBytes> bytes) noexcept : mBytes(bytes) {}

        std::array<std::byte, ContentManifestIdBytes> mBytes{};
    };

    // Open-world manifest bound to a matched ESM loadout: accepts any exterior
    // coordinate in exteriorWorldspace (-32768..32767) and any loadout-derived
    // interior CellSpaceId (high-bit tagged 0b10...).
    class ContentManifest
    {
    public:
        static std::optional<ContentManifest> createOpenWorld(ContentManifestId id,
            CellSpaceId exteriorWorldspace, AppearanceId defaultAppearance,
            MovementProfile movementProfile) noexcept;

        constexpr ContentManifestId id() const noexcept { return mId; }
        constexpr CellSpaceId exteriorWorldspace() const noexcept { return mExteriorWorldspace; }
        constexpr AppearanceId defaultAppearance() const noexcept { return mDefaultAppearance; }
        constexpr MovementProfile movementProfile() const noexcept { return mMovementProfile; }
        bool contains(const CellId& cell) const noexcept;
        std::optional<CellSpaceKind> kind(CellSpaceId id) const noexcept;

        friend constexpr bool operator==(const ContentManifest&, const ContentManifest&) noexcept = default;

    private:
        constexpr ContentManifest(ContentManifestId id, CellSpaceId exteriorWorldspace,
            AppearanceId defaultAppearance, MovementProfile movementProfile) noexcept
            : mId(id)
            , mExteriorWorldspace(exteriorWorldspace)
            , mDefaultAppearance(defaultAppearance)
            , mMovementProfile(movementProfile)
        {
        }

        ContentManifestId mId;
        CellSpaceId mExteriorWorldspace;
        AppearanceId mDefaultAppearance;
        MovementProfile mMovementProfile;
    };

    // Deterministic identity for engine-independent tests only.
    ContentManifestId testContentManifestId() noexcept;
    ContentManifest testContentManifest() noexcept;
    std::optional<CellId> parseCellId(std::string_view value) noexcept;
    std::optional<MovementProfile> parseMovementProfile(std::string_view value) noexcept;
}

#endif
