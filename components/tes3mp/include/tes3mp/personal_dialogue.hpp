#ifndef TES3MP_PERSONAL_DIALOGUE_HPP
#define TES3MP_PERSONAL_DIALOGUE_HPP
#include "command_primitives.hpp"
#include "session_types.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace TES3MP
{
    inline constexpr uint64_t StockDialogueStory = UINT64_MAX;
    inline constexpr std::string_view StockDialogueGreeting = "@greeting";
    inline constexpr std::string_view StockDialogueOpen = "@open";
    inline constexpr std::string_view StockDialogueClose = "@close";
    inline constexpr std::string_view StockDialoguePersuade = "@persuade";
    inline constexpr std::string_view StockDialoguePickpocketOpen = "@pickpocket_open";
    inline constexpr std::string_view StockDialoguePickpocketClose = "@pickpocket_close";
    enum class PersuasionAction : std::int32_t
    {
        Admire = 0,
        Intimidate = 1,
        Taunt = 2,
        Bribe10 = 3,
        Bribe100 = 4,
        Bribe1000 = 5,
    };
    struct DialogueIntent
    {
        uint64_t story = 0, speaker = 0, life = 0, revision = 0;
        std::string topic;
        int32_t choice = -1;
        bool operator==(const DialogueIntent&) const = default;
    };
    struct ClientDialogueIntent
    {
        SessionId sessionId;
        SessionGeneration sessionGeneration;
        CommandSequence commandSequence;
        CommandId commandId;
        CanonicalRevision observedCanonicalRevision;
        DialogueIntent intent;
        bool operator==(const ClientDialogueIntent&) const = default;
    };
    struct DialogueChoice
    {
        std::string text;
        int32_t id;
        bool operator==(const DialogueChoice&) const = default;
    };
    struct DialogueQuest
    {
        std::string topic;
        int32_t index;
        bool finished;
        bool operator==(const DialogueQuest&) const = default;
    };
    struct DialogueEntry
    {
        std::string topic, info;
        std::string text;
        int32_t day = 0, month = 0, dayOfMonth = 0;
        bool operator==(const DialogueEntry&) const = default;
    };
    struct DialogueEncounterStatus
    {
        uint64_t reference = 0, life = 0, waitSince = 0, respawnTick = 0, reservedLife = 0;
        std::string sourceName;
        uint64_t partyId = 0, partyRevision = 0, controller = 0, controllerRevision = 0, physicalScope = 1;
        bool helper = false, separated = false;
        bool operator==(const DialogueEncounterStatus&) const = default;
    };
    struct DialogueAvailableTopic
    {
        std::string topic;
        uint64_t story = 0;
        uint8_t flags = 0; // Bit 0: actor-specific topic, Bit 1: exhausted.
        bool operator==(const DialogueAvailableTopic&) const = default;
    };
    // Full personal progression is recoverable. Response/messages/speakerTopics are transient:
    // only the transaction that executes an occurrence may publish them.
    struct ReliablePersonalDialogue
    {
        SessionId targetSessionId;
        SessionGeneration targetSessionGeneration;
        ServerTick serverTick;
        CanonicalRevision canonicalRevision;
        uint64_t story = 0, revision = 0, speaker = 0, life = 0, command = 0;
        std::string topic, response;
        std::vector<DialogueChoice> choices;
        std::vector<DialogueQuest> quests;
        std::vector<DialogueEntry> entries;
        std::vector<std::string> topics, messages;
        std::optional<DialogueEncounterStatus> encounter;
        bool goodbye = false;
        std::optional<std::vector<DialogueAvailableTopic>> speakerTopics;
        bool forceOpen = false;
        bool lockMovement = false;
        std::optional<std::int32_t> speakerDisposition;
        bool operator==(const ReliablePersonalDialogue&) const = default;
    };
    inline constexpr size_t MaximumPersonalDialogueBytes = 32768;
    inline constexpr size_t MaximumClientPersonalDialogueStories = 64;
    inline constexpr size_t MaximumSpeakerTopics = 128;
    enum class PartyCommandKind : std::uint8_t
    {
        Enroll = 1,
        Leave = 2,
        Dissolve = 3,
        Resume = 4,
        TransferController = 5,
    };
    struct PartyIntent
    {
        uint64_t story = 0, partyId = 0, controller = 0, targetPlayer = 0;
        PartyCommandKind kind = PartyCommandKind::Enroll;
        bool helper = false;
        bool operator==(const PartyIntent&) const = default;
    };
    struct ClientPartyCommand
    {
        SessionId sessionId;
        SessionGeneration sessionGeneration;
        CommandSequence commandSequence;
        CommandId commandId;
        CanonicalRevision observedCanonicalRevision;
        PartyIntent intent;
        bool operator==(const ClientPartyCommand&) const = default;
    };
    bool validDialogueIntent(const DialogueIntent&) noexcept;
    bool validPartyIntent(const PartyIntent&) noexcept;
    bool validPersonalDialogue(const ReliablePersonalDialogue&) noexcept;
    std::vector<std::byte> encodeClientDialogueIntent(const ClientDialogueIntent&);
    std::optional<ClientDialogueIntent> decodeClientDialogueIntent(std::span<const std::byte>);
    std::vector<std::byte> encodeClientPartyCommand(const ClientPartyCommand&);
    std::optional<ClientPartyCommand> decodeClientPartyCommand(std::span<const std::byte>);
    std::vector<std::byte> encodeReliablePersonalDialogue(const ReliablePersonalDialogue&);
    std::optional<ReliablePersonalDialogue> decodeReliablePersonalDialogue(std::span<const std::byte>);
}
#endif
