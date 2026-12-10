#ifndef TES3MP_PROTOCOL_FRAME_HPP
#define TES3MP_PROTOCOL_FRAME_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace TES3MP
{
    inline constexpr std::array<std::byte, 4> ProtocolFrameMagic{ std::byte{ 'T' }, std::byte{ '3' }, std::byte{ 'M' },
        std::byte{ 'P' } };
    inline constexpr std::uint8_t ProtocolFrameFormatVersion = 1;
    inline constexpr std::size_t ProtocolFrameHeaderBytes = 12;

    inline constexpr std::size_t SessionControlMaximumPayloadBytes = 4 * 1024;
    inline constexpr std::size_t ReliableOperationMaximumPayloadBytes = 16 * 1024;
    inline constexpr std::size_t NativeGroundMaximumPayloadBytes = 512 * 1024 - ProtocolFrameHeaderBytes;
    inline constexpr std::size_t LatestWinsSnapshotMaximumPayloadBytes = 64 * 1024;
    // Fits within a single 1,200-byte UDP/GNS MTU including the 12-byte T3MP header.
    inline constexpr std::size_t CompactSnapshotMaximumPayloadBytes = 1138;
    inline constexpr std::size_t PresentationSampleMaximumPayloadBytes = 1024;

    enum class MessageClass : std::uint8_t
    {
        SessionControl = 1,
        ReliableOperation = 2,
        LatestWinsSnapshot = 3,
        PresentationSample = 4,
        PlayerControlSample = 5,
    };

    enum class MessageKind : std::uint16_t
    {
        ClientHello = 0x0001,
        ServerHello = 0x0002,
        SessionRejected = 0x0003,
        AuthenticationRequest = 0x0004,
        AuthenticationAccepted = 0x0005,
        AuthenticationRejected = 0x0006,
        ReliableOperation = 0x0100,
        ReliableObservationBatch = 0x0101,
        SessionResyncRequest = 0x0102,
        ReliableInterestBaseline = 0x0103,
        ReliableActorInterestBaseline = 0x0104,
        ReliableInteractiveObjectInterestBaseline = 0x0105,
        ClientInteractObjectCommand = 0x0106,
        ReliablePlayerInventoryBaseline = 0x0107,
        ReliableContainerInventoryBaseline = 0x0108,
        ReliableGroundItemBaseline = 0x0109,
        ClientInventoryTransactionCommand = 0x010a,
        ClientMeleeAttackCommand = 0x010b,
        ReliableCombatEventBatch = 0x010c,
        ClientCharacterCreationCommand = 0x010d,
        ReliableCharacterProfile = 0x010e,
        ClientDialogueChoiceCommand = 0x010f,
        ReliableDialogueChoiceResult = 0x0110,
        ReliableWeatherState = 0x0111,
        ReliableWorldTimeState = 0x0112,
        ClientMagicUseCommand = 0x0113,
        ClientDoorObstruction = 0x0114,
        ReliableAmbientBatch = 0x0115,
        ClientDialogueIntent = 0x0116,
        ReliablePersonalDialogue = 0x0117,
        ClientPartyCommand = 0x0118,
        ReliableDoorStateUpdate = 0x0119,
        ReliableEquipmentUpdate = 0x011a,
        ReliableGroundCellPatch = 0x011b,
        LatestWinsSnapshot = 0x0200,
        LatestWinsActorSnapshot = 0x0201,
        LatestWinsEquipmentSnapshot = 0x0202,
        LatestWinsCombatSnapshot = 0x0203,
        CompactWorldSnapshotChunk = 0x0204,
        ClientVrPoseSample = 0x0300,
        ServerVrPoseSnapshot = 0x0301,
        ClientPlayerControls = 0x0302,
        CompactPlayerControls = 0x0303,
    };

    struct MessageDescriptor
    {
        MessageKind kind;
        MessageClass messageClass;
        std::size_t maximumPayloadBytes;

        friend constexpr bool operator==(MessageDescriptor, MessageDescriptor) noexcept = default;
    };

    constexpr std::optional<MessageDescriptor> messageDescriptor(MessageKind kind) noexcept
    {
        switch (kind)
        {
            case MessageKind::ClientHello:
            case MessageKind::ServerHello:
            case MessageKind::SessionRejected:
            case MessageKind::AuthenticationRequest:
            case MessageKind::AuthenticationAccepted:
            case MessageKind::AuthenticationRejected:
            case MessageKind::SessionResyncRequest:
                return MessageDescriptor{ kind, MessageClass::SessionControl, SessionControlMaximumPayloadBytes };
            case MessageKind::ReliableOperation:
            case MessageKind::ReliableObservationBatch:
            case MessageKind::ReliableInterestBaseline:
            case MessageKind::ReliableActorInterestBaseline:
            case MessageKind::ReliableInteractiveObjectInterestBaseline:
            case MessageKind::ClientInteractObjectCommand:
            case MessageKind::ReliablePlayerInventoryBaseline:
            case MessageKind::ReliableContainerInventoryBaseline:
            case MessageKind::ClientInventoryTransactionCommand:
            case MessageKind::ClientMeleeAttackCommand:
            case MessageKind::ReliableCombatEventBatch:
            case MessageKind::ClientCharacterCreationCommand:
            case MessageKind::ReliableCharacterProfile:
            case MessageKind::ClientDialogueChoiceCommand:
            case MessageKind::ReliableDialogueChoiceResult:
            case MessageKind::ReliableWeatherState:
            case MessageKind::ReliableWorldTimeState:
            case MessageKind::ClientMagicUseCommand:
            case MessageKind::ClientDoorObstruction:
                return MessageDescriptor{ kind, MessageClass::ReliableOperation, ReliableOperationMaximumPayloadBytes };
            case MessageKind::ClientDialogueIntent:
                return MessageDescriptor{ kind, MessageClass::ReliableOperation, 256 };
            case MessageKind::ClientPartyCommand:
                return MessageDescriptor{ kind, MessageClass::ReliableOperation, 128 };
            case MessageKind::ReliablePersonalDialogue:
                return MessageDescriptor{ kind, MessageClass::ReliableOperation, 32768 };
            case MessageKind::ReliableAmbientBatch:
                return MessageDescriptor{ kind, MessageClass::ReliableOperation, 2300 };
            case MessageKind::ReliableGroundItemBaseline:
                return MessageDescriptor{ kind, MessageClass::ReliableOperation, NativeGroundMaximumPayloadBytes };
            case MessageKind::ReliableDoorStateUpdate:
                return MessageDescriptor{ kind, MessageClass::ReliableOperation, 4096 };
            case MessageKind::ReliableEquipmentUpdate:
            case MessageKind::ReliableGroundCellPatch:
                return MessageDescriptor{ kind, MessageClass::ReliableOperation, 65536 };
            case MessageKind::LatestWinsSnapshot:
            case MessageKind::LatestWinsActorSnapshot:
            case MessageKind::LatestWinsEquipmentSnapshot:
            case MessageKind::LatestWinsCombatSnapshot:
                return MessageDescriptor{ kind, MessageClass::LatestWinsSnapshot,
                    LatestWinsSnapshotMaximumPayloadBytes };
            case MessageKind::CompactWorldSnapshotChunk:
                return MessageDescriptor{ kind, MessageClass::LatestWinsSnapshot,
                    CompactSnapshotMaximumPayloadBytes };
            case MessageKind::ClientVrPoseSample:
            case MessageKind::ServerVrPoseSnapshot:
                return MessageDescriptor{ kind, MessageClass::PresentationSample,
                    PresentationSampleMaximumPayloadBytes };
            case MessageKind::ClientPlayerControls:
                return MessageDescriptor{ kind, MessageClass::PlayerControlSample, PresentationSampleMaximumPayloadBytes };
            case MessageKind::CompactPlayerControls:
                return MessageDescriptor{ kind, MessageClass::PlayerControlSample, 256 };
        }
        return std::nullopt;
    }

    constexpr std::optional<std::size_t> maximumPayloadBytes(MessageClass messageClass) noexcept
    {
        switch (messageClass)
        {
            case MessageClass::SessionControl:
                return SessionControlMaximumPayloadBytes;
            case MessageClass::ReliableOperation:
                return NativeGroundMaximumPayloadBytes;
            case MessageClass::LatestWinsSnapshot:
                return LatestWinsSnapshotMaximumPayloadBytes;
            case MessageClass::PresentationSample:
            case MessageClass::PlayerControlSample:
                return PresentationSampleMaximumPayloadBytes;
        }
        return std::nullopt;
    }

    enum class FrameErrorStage : std::uint8_t
    {
        Header,
        Classification,
        PayloadBudget,
        FrameLength,
    };

    enum class FrameErrorCode : std::uint8_t
    {
        TruncatedHeader,
        InvalidMagic,
        UnsupportedFormatVersion,
        UnknownMessageClass,
        UnknownMessageKind,
        ClassKindMismatch,
        EmptyPayload,
        PayloadTooLarge,
        FrameLengthMismatch,
    };

    struct FrameError
    {
        FrameErrorStage stage;
        FrameErrorCode code;
        std::uint8_t observedFormatVersion = 0;
        std::uint8_t observedMessageClass = 0;
        std::uint16_t observedMessageKind = 0;
        std::size_t observedBytes = 0;
        std::size_t limitBytes = 0;

        friend constexpr bool operator==(FrameError, FrameError) noexcept = default;
    };

    class DecodedFrame
    {
    public:
        MessageClass messageClass() const noexcept { return mMessageClass; }
        MessageKind messageKind() const noexcept { return mMessageKind; }
        std::span<const std::byte> payload() const noexcept { return mPayload; }

    private:
        friend std::variant<DecodedFrame, FrameError> decodeProtocolFrame(std::span<const std::byte> frame);

        DecodedFrame(MessageClass messageClass, MessageKind messageKind, std::vector<std::byte> payload)
            : mMessageClass(messageClass)
            , mMessageKind(messageKind)
            , mPayload(std::move(payload))
        {
        }

        MessageClass mMessageClass;
        MessageKind mMessageKind;
        std::vector<std::byte> mPayload;
    };

    using FrameDecodeResult = std::variant<DecodedFrame, FrameError>;
    using FrameEncodeResult = std::variant<std::vector<std::byte>, FrameError>;

    FrameDecodeResult decodeProtocolFrame(std::span<const std::byte> frame);
    FrameEncodeResult encodeProtocolFrame(
        MessageClass messageClass, MessageKind messageKind, std::span<const std::byte> payload);
}

#endif
