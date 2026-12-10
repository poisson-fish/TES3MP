#ifndef TES3MP_PROTOCOL_HANDSHAKE_HPP
#define TES3MP_PROTOCOL_HANDSHAKE_HPP

#include "content_identity.hpp"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace TES3MP
{
    inline constexpr std::size_t MaximumOptionalCapabilityCount = 40;
    inline constexpr std::size_t MaximumRequiredCapabilityCount = 32;
    inline constexpr std::size_t MaximumNegotiatedCapabilityCount
        = MaximumOptionalCapabilityCount + MaximumRequiredCapabilityCount;
    inline constexpr std::uint32_t VrPoseCapabilityValue = 1;
    inline constexpr std::uint32_t ActorReplicationCapabilityValue = 2;
    inline constexpr std::uint32_t InteractiveObjectReplicationCapabilityValue = 3;
    inline constexpr std::uint32_t InventoryReplicationCapabilityValue = 4;
    inline constexpr std::uint32_t CombatReplicationCapabilityValue = 5;
    inline constexpr std::uint32_t CharacterCreationCapabilityValue = 6;
    inline constexpr std::uint32_t DialogueChoiceCapabilityValue = 7;
    inline constexpr std::uint32_t WeatherReplicationCapabilityValue = 8;
    inline constexpr std::uint32_t WorldTimeReplicationCapabilityValue = 9;
    inline constexpr std::uint32_t AuthoritativeWaitRestCapabilityValue = 10;
    inline constexpr std::uint32_t AuthoritativeSecurityCapabilityValue = 11;
    inline constexpr std::uint32_t AuthoritativeInstantMagicCapabilityValue = 12;
    inline constexpr std::uint32_t AuthoritativeTimedAreaMagicCapabilityValue = 13;
    inline constexpr std::uint32_t NativeDoorCapabilityValue = 14;
    inline constexpr std::uint32_t NativeTeleportCapabilityValue = 15;
    inline constexpr std::uint32_t NativeEnvironmentCapabilityValue = 16;
    inline constexpr std::uint32_t NativeStreamingCapabilityValue = 17;
    inline constexpr std::uint32_t NativeLeveledActorsCapabilityValue = 18;
    inline constexpr std::uint32_t NativeActorMotionCapabilityValue = 19;
    // T3C2 cast events identify both player and placement/life casters.
    inline constexpr std::uint32_t ActorCastReplicationCapabilityValue = 20;
    inline constexpr std::uint32_t ActorCastLifecycleCapabilityValue = 21;
    inline constexpr std::uint32_t PlayerSwingPresentationCapabilityValue = 22;
    inline constexpr std::uint32_t KnockoutPresentationCapabilityValue = 23;
    inline constexpr std::uint32_t ExpandedCombatEffectsCapabilityValue = 24;

    inline constexpr std::uint32_t ActorPresentationCapabilityValue = 30;
    inline constexpr std::uint32_t MagicVisualReplicationCapabilityValue = 30;
    inline constexpr std::uint32_t MagicEffectVisualLoopsCapabilityValue = 31;
    // Player cast events and actor presentation carry respawned player lives.
    inline constexpr std::uint32_t PlayerLifeReplicationCapabilityValue = 32;
    inline constexpr std::uint32_t CommittedDeathPresentationCapabilityValue = 33;
    inline constexpr std::uint32_t SpellApplicationPresentationCapabilityValue = 34;
    inline constexpr std::uint32_t ExtendedSpellSourcesCapabilityValue = 35;
    inline constexpr std::uint32_t PlayerAppearanceCapabilityValue = 36;
    inline constexpr std::uint32_t PlayerRespawnCapabilityValue = 37;
    inline constexpr std::uint32_t PlayerPhysicsCapabilityValue = 38;
    inline constexpr std::uint32_t AmbientPresentationCapabilityValue = 39;

    inline constexpr std::uint32_t PersonalDialogueCapabilityValue = 40;
    inline constexpr std::uint32_t StoryEncounterCapabilityValue = 41;
    inline constexpr std::uint32_t StoryRelocationCapabilityValue = 42;
    inline constexpr std::uint32_t ScalableWireCapabilityValue = 43;

    class CapabilityId
    {
    public:
        static constexpr std::optional<CapabilityId> fromValue(std::uint32_t value) noexcept
        {
            if (value == 0)
                return std::nullopt;
            return CapabilityId(value);
        }

        constexpr std::uint32_t value() const noexcept { return mValue; }

        friend constexpr bool operator==(CapabilityId, CapabilityId) noexcept = default;
        friend constexpr auto operator<=>(CapabilityId, CapabilityId) noexcept = default;

    private:
        constexpr explicit CapabilityId(std::uint32_t value) noexcept
            : mValue(value)
        {
        }

        std::uint32_t mValue;
    };

    inline constexpr CapabilityId actorCastReplicationCapability() noexcept
    { return *CapabilityId::fromValue(ActorCastReplicationCapabilityValue); }
    inline constexpr CapabilityId storyEncounterCapability() noexcept
    { return *CapabilityId::fromValue(StoryEncounterCapabilityValue); }
    inline constexpr CapabilityId storyRelocationCapability() noexcept
    { return *CapabilityId::fromValue(StoryRelocationCapabilityValue); }
    inline constexpr CapabilityId scalableWireCapability() noexcept
    { return *CapabilityId::fromValue(ScalableWireCapabilityValue); }
    inline constexpr CapabilityId personalDialogueCapability() noexcept
    {
        return *CapabilityId::fromValue(PersonalDialogueCapabilityValue);
    }
    inline constexpr CapabilityId ambientPresentationCapability() noexcept
    { return *CapabilityId::fromValue(AmbientPresentationCapabilityValue); }

    inline constexpr CapabilityId actorCastLifecycleCapability() noexcept
    { return *CapabilityId::fromValue(ActorCastLifecycleCapabilityValue); }
    inline constexpr CapabilityId playerSwingPresentationCapability() noexcept
    { return *CapabilityId::fromValue(PlayerSwingPresentationCapabilityValue); }

    inline constexpr CapabilityId actorPresentationCapability() noexcept
    { return *CapabilityId::fromValue(ActorPresentationCapabilityValue); }

    inline constexpr CapabilityId playerLifeReplicationCapability() noexcept
    { return *CapabilityId::fromValue(PlayerLifeReplicationCapabilityValue); }
    inline constexpr CapabilityId committedDeathPresentationCapability() noexcept
    { return *CapabilityId::fromValue(CommittedDeathPresentationCapabilityValue); }
    inline constexpr CapabilityId spellApplicationPresentationCapability() noexcept
    { return *CapabilityId::fromValue(SpellApplicationPresentationCapabilityValue); }

    inline constexpr CapabilityId extendedSpellSourcesCapability() noexcept
    { return *CapabilityId::fromValue(ExtendedSpellSourcesCapabilityValue); }

    inline constexpr CapabilityId magicVisualReplicationCapability() noexcept
    { return *CapabilityId::fromValue(MagicVisualReplicationCapabilityValue); }

    inline constexpr CapabilityId magicEffectVisualLoopsCapability() noexcept
    { return *CapabilityId::fromValue(MagicEffectVisualLoopsCapabilityValue); }

    inline constexpr CapabilityId expandedCombatEffectsCapability() noexcept
    { return *CapabilityId::fromValue(ExpandedCombatEffectsCapabilityValue); }
    inline constexpr CapabilityId knockoutPresentationCapability() noexcept
    { return *CapabilityId::fromValue(KnockoutPresentationCapabilityValue); }

    inline constexpr CapabilityId vrPoseCapability() noexcept
    {
        return *CapabilityId::fromValue(VrPoseCapabilityValue);
    }

    inline constexpr CapabilityId actorReplicationCapability() noexcept
    {
        return *CapabilityId::fromValue(ActorReplicationCapabilityValue);
    }

    inline constexpr CapabilityId interactiveObjectReplicationCapability() noexcept
    {
        return *CapabilityId::fromValue(InteractiveObjectReplicationCapabilityValue);
    }

    inline constexpr CapabilityId inventoryReplicationCapability() noexcept
    {
        return *CapabilityId::fromValue(InventoryReplicationCapabilityValue);
    }
    inline constexpr CapabilityId nativeDoorCapability() noexcept
    {
        return *CapabilityId::fromValue(NativeDoorCapabilityValue);
    }
    inline constexpr CapabilityId nativeTeleportCapability() noexcept
    {
        return *CapabilityId::fromValue(NativeTeleportCapabilityValue);
    }

    inline constexpr CapabilityId nativeActorMotionCapability() noexcept
    { return *CapabilityId::fromValue(NativeActorMotionCapabilityValue); }

    inline constexpr CapabilityId nativeLeveledActorsCapability() noexcept
    { return *CapabilityId::fromValue(NativeLeveledActorsCapabilityValue); }

    inline constexpr CapabilityId nativeStreamingCapability() noexcept
    {
        return *CapabilityId::fromValue(NativeStreamingCapabilityValue);
    }

    inline constexpr CapabilityId nativeEnvironmentCapability() noexcept
    {
        return *CapabilityId::fromValue(NativeEnvironmentCapabilityValue);
    }

    inline constexpr CapabilityId combatReplicationCapability() noexcept
    {
        return *CapabilityId::fromValue(CombatReplicationCapabilityValue);
    }

    inline constexpr CapabilityId characterCreationCapability() noexcept
    {
        return *CapabilityId::fromValue(CharacterCreationCapabilityValue);
    }

    inline constexpr CapabilityId playerAppearanceCapability() noexcept
    {
        return *CapabilityId::fromValue(PlayerAppearanceCapabilityValue);
    }
    inline constexpr CapabilityId playerRespawnCapability() noexcept
    { return *CapabilityId::fromValue(PlayerRespawnCapabilityValue); }
    inline constexpr CapabilityId playerPhysicsCapability() noexcept
    { return *CapabilityId::fromValue(PlayerPhysicsCapabilityValue); }

    inline constexpr CapabilityId dialogueChoiceCapability() noexcept
    {
        return *CapabilityId::fromValue(DialogueChoiceCapabilityValue);
    }

    inline constexpr CapabilityId weatherReplicationCapability() noexcept
    {
        return *CapabilityId::fromValue(WeatherReplicationCapabilityValue);
    }

    inline constexpr CapabilityId worldTimeReplicationCapability() noexcept
    {
        return *CapabilityId::fromValue(WorldTimeReplicationCapabilityValue);
    }

    inline constexpr CapabilityId authoritativeWaitRestCapability() noexcept
    {
        return *CapabilityId::fromValue(AuthoritativeWaitRestCapabilityValue);
    }

    inline constexpr CapabilityId authoritativeSecurityCapability() noexcept
    {
        return *CapabilityId::fromValue(AuthoritativeSecurityCapabilityValue);
    }

    inline constexpr CapabilityId authoritativeInstantMagicCapability() noexcept
    {
        return *CapabilityId::fromValue(AuthoritativeInstantMagicCapabilityValue);
    }

    inline constexpr CapabilityId authoritativeTimedAreaMagicCapability() noexcept
    {
        return *CapabilityId::fromValue(AuthoritativeTimedAreaMagicCapabilityValue);
    }

    struct ProtocolVersion
    {
        std::uint16_t major;
        std::uint16_t minor;

        friend constexpr bool operator==(ProtocolVersion, ProtocolVersion) noexcept = default;
    };

    enum class HandshakeErrorStage : std::uint8_t
    {
        SizePrefix,
        Identifier,
        Verification,
        SemanticValidation,
    };

    enum class HandshakeErrorCode : std::uint8_t
    {
        PayloadTooSmall,
        PayloadTooLarge,
        PayloadLengthMismatch,
        InvalidIdentifier,
        VerificationFailed,
        InvalidVersionRange,
        TooManyCapabilities,
        ZeroCapability,
        CapabilitiesNotStrictlySorted,
        CapabilityInBothSets,
        UnknownRejectionReason,
        MissingRejectionCapability,
        UnexpectedRejectionCapability,
        InvalidContentManifestId,
    };

    struct HandshakeError
    {
        HandshakeErrorStage stage;
        HandshakeErrorCode code;
        std::size_t observed = 0;
        std::size_t limit = 0;
        std::uint32_t capability = 0;

        friend constexpr bool operator==(HandshakeError, HandshakeError) noexcept = default;
    };

    class ProtocolVersionRange
    {
    public:
        static std::variant<ProtocolVersionRange, HandshakeError> create(
            std::uint16_t major, std::uint16_t minimumMinor, std::uint16_t maximumMinor) noexcept;

        constexpr std::uint16_t major() const noexcept { return mMajor; }
        constexpr std::uint16_t minimumMinor() const noexcept { return mMinimumMinor; }
        constexpr std::uint16_t maximumMinor() const noexcept { return mMaximumMinor; }

        friend constexpr bool operator==(ProtocolVersionRange, ProtocolVersionRange) noexcept = default;

    private:
        constexpr ProtocolVersionRange(
            std::uint16_t major, std::uint16_t minimumMinor, std::uint16_t maximumMinor) noexcept
            : mMajor(major)
            , mMinimumMinor(minimumMinor)
            , mMaximumMinor(maximumMinor)
        {
        }

        std::uint16_t mMajor;
        std::uint16_t mMinimumMinor;
        std::uint16_t mMaximumMinor;
    };

    class CapabilityOffer
    {
    public:
        static std::variant<CapabilityOffer, HandshakeError> create(ProtocolVersionRange versions,
            std::span<const CapabilityId> optionalCapabilities, std::span<const CapabilityId> requiredCapabilities,
            ContentManifestId contentManifest = testContentManifestId());

        const ProtocolVersionRange& versions() const noexcept { return mVersions; }
        std::span<const CapabilityId> optionalCapabilities() const noexcept { return mOptionalCapabilities; }
        std::span<const CapabilityId> requiredCapabilities() const noexcept { return mRequiredCapabilities; }
        const ContentManifestId& contentManifest() const noexcept { return mContentManifest; }

    private:
        friend class ClientHello;

        CapabilityOffer(ProtocolVersionRange versions, std::vector<CapabilityId> optionalCapabilities,
            std::vector<CapabilityId> requiredCapabilities, ContentManifestId contentManifest)
            : mVersions(versions)
            , mOptionalCapabilities(std::move(optionalCapabilities))
            , mRequiredCapabilities(std::move(requiredCapabilities))
            , mContentManifest(contentManifest)
        {
        }

        ProtocolVersionRange mVersions;
        std::vector<CapabilityId> mOptionalCapabilities;
        std::vector<CapabilityId> mRequiredCapabilities;
        ContentManifestId mContentManifest;
    };

    class ClientHello
    {
    public:
        static ClientHello fromOffer(CapabilityOffer offer) { return ClientHello(std::move(offer)); }

        const ProtocolVersionRange& versions() const noexcept { return mOffer.versions(); }
        std::span<const CapabilityId> optionalCapabilities() const noexcept { return mOffer.optionalCapabilities(); }
        std::span<const CapabilityId> requiredCapabilities() const noexcept { return mOffer.requiredCapabilities(); }
        const ContentManifestId& contentManifest() const noexcept { return mOffer.contentManifest(); }

    private:
        friend std::variant<ClientHello, HandshakeError> decodeClientHello(std::span<const std::byte> payload);

        explicit ClientHello(CapabilityOffer offer)
            : mOffer(std::move(offer))
        {
        }

        CapabilityOffer mOffer;
    };

    class ServerHello
    {
    public:
        ProtocolVersion selectedVersion() const noexcept { return mSelectedVersion; }
        std::span<const CapabilityId> negotiatedCapabilities() const noexcept { return mNegotiatedCapabilities; }
        const ContentManifestId& contentManifest() const noexcept { return mContentManifest; }

    private:
        friend std::variant<ServerHello, HandshakeError> decodeServerHello(std::span<const std::byte> payload);
        friend std::variant<ServerHello, class SessionRejected> negotiateClientHello(
            const ClientHello& client, const CapabilityOffer& server);

        ServerHello(ProtocolVersion selectedVersion, std::vector<CapabilityId> negotiatedCapabilities,
            ContentManifestId contentManifest)
            : mSelectedVersion(selectedVersion)
            , mNegotiatedCapabilities(std::move(negotiatedCapabilities))
            , mContentManifest(contentManifest)
        {
        }

        ProtocolVersion mSelectedVersion;
        std::vector<CapabilityId> mNegotiatedCapabilities;
        ContentManifestId mContentManifest;
    };

    enum class SessionRejectionReason : std::uint8_t
    {
        ProtocolMajorMismatch = 1,
        NoCompatibleMinor = 2,
        UnsupportedRequiredCapability = 3,
        ContentManifestMismatch = 4,
    };

    class SessionRejected
    {
    public:
        SessionRejectionReason reason() const noexcept { return mReason; }
        const ProtocolVersionRange& serverVersions() const noexcept { return mServerVersions; }
        std::optional<CapabilityId> unsupportedCapability() const noexcept { return mUnsupportedCapability; }

    private:
        friend std::variant<SessionRejected, HandshakeError> decodeSessionRejected(std::span<const std::byte> payload);
        friend std::variant<ServerHello, SessionRejected> negotiateClientHello(
            const ClientHello& client, const CapabilityOffer& server);

        SessionRejected(SessionRejectionReason reason, ProtocolVersionRange serverVersions,
            std::optional<CapabilityId> unsupportedCapability) noexcept
            : mReason(reason)
            , mServerVersions(serverVersions)
            , mUnsupportedCapability(unsupportedCapability)
        {
        }

        SessionRejectionReason mReason;
        ProtocolVersionRange mServerVersions;
        std::optional<CapabilityId> mUnsupportedCapability;
    };

    enum class InitialPeerProtocol : std::uint8_t
    {
        NeedMoreBytes,
        Vnext,
        LegacyOrUnknown,
    };

    using ClientHelloDecodeResult = std::variant<ClientHello, HandshakeError>;
    using ServerHelloDecodeResult = std::variant<ServerHello, HandshakeError>;
    using SessionRejectedDecodeResult = std::variant<SessionRejected, HandshakeError>;
    using NegotiationResult = std::variant<ServerHello, SessionRejected>;

    std::vector<std::byte> encodeClientHello(const ClientHello& value);
    std::vector<std::byte> encodeServerHello(const ServerHello& value);
    std::vector<std::byte> encodeSessionRejected(const SessionRejected& value);

    ClientHelloDecodeResult decodeClientHello(std::span<const std::byte> payload);
    ServerHelloDecodeResult decodeServerHello(std::span<const std::byte> payload);
    SessionRejectedDecodeResult decodeSessionRejected(std::span<const std::byte> payload);

    NegotiationResult negotiateClientHello(const ClientHello& client, const CapabilityOffer& server);
    InitialPeerProtocol classifyInitialPeerProtocol(std::span<const std::byte> bytes) noexcept;
}

#endif
