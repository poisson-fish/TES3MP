#include <algorithm>
#include <bit>
#include <stdexcept>
#include <tes3mp/personal_dialogue.hpp>

namespace TES3MP
{
    namespace
    {
        bool textValid(std::string_view value, size_t bound, bool empty = true)
        {
            return (empty || !value.empty()) && value.size() <= bound && value.find('\0') == value.npos;
        }
        bool asciiCiEqual(std::string_view a, std::string_view b) noexcept
        {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                unsigned char ca = static_cast<unsigned char>(a[i]);
                unsigned char cb = static_cast<unsigned char>(b[i]);
                if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
                if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
                if (ca != cb)
                    return false;
            }
            return true;
        }
        struct Writer
        {
            std::vector<std::byte> bytes;
            explicit Writer(unsigned version = 1) : bytes{std::byte(version)} {}
            void word(uint64_t value)
            {
                for (unsigned i = 0; i < 8; ++i)
                    bytes.push_back(std::byte(value >> (8 * i)));
            }
            void string(const std::string& value)
            {
                word(value.size());
                for (unsigned char c : value)
                    bytes.push_back(std::byte(c));
            }
        };
        struct Reader
        {
            std::span<const std::byte> bytes;
            explicit Reader(std::span<const std::byte> input, size_t bound, unsigned version = 1)
                : bytes(input)
            {
                if (bytes.empty() || bytes.size() > bound || bytes[0] != std::byte(version))
                    throw std::invalid_argument("dialogue frame");
                bytes = bytes.subspan(1);
            }
            uint64_t word()
            {
                if (bytes.size() < 8)
                    throw std::invalid_argument("dialogue word");
                uint64_t value = 0;
                for (unsigned i = 0; i < 8; ++i)
                    value |= uint64_t(std::to_integer<unsigned char>(bytes[i])) << (8 * i);
                bytes = bytes.subspan(8);
                return value;
            }
            size_t count(size_t bound)
            {
                auto n = word();
                if (n > bound)
                    throw std::invalid_argument("dialogue bound");
                return size_t(n);
            }
            int32_t integer()
            {
                auto value = word();
                if (value > UINT32_MAX)
                    throw std::invalid_argument("dialogue integer");
                return std::bit_cast<int32_t>(uint32_t(value));
            }
            std::string string(size_t bound)
            {
                auto n = count(bound);
                if (n > bytes.size())
                    throw std::invalid_argument("dialogue text");
                std::string value(reinterpret_cast<const char*>(bytes.data()), n);
                bytes = bytes.subspan(n);
                if (!textValid(value, bound))
                    throw std::invalid_argument("dialogue text");
                return value;
            }
            template <class T>
            T strong()
            {
                auto value = T::fromValue(word());
                if (!value)
                    throw std::invalid_argument("dialogue identity");
                return *value;
            }
        };
        void intent(Writer& w, const DialogueIntent& v)
        {
            w.word(v.story);
            w.word(v.speaker);
            w.word(v.life);
            w.word(v.revision);
            w.string(v.topic);
            w.word(std::bit_cast<uint32_t>(v.choice));
        }
    }
    bool validDialogueIntent(const DialogueIntent& value) noexcept
    {
        return value.story && value.speaker && value.life && value.revision != UINT64_MAX && value.choice >= -1
            && textValid(value.topic, 128, false);
    }
    bool validPartyIntent(const PartyIntent& value) noexcept
    {
        if (!value.story || value.story == StockDialogueStory)
            return false;
        switch (value.kind)
        {
            case PartyCommandKind::Enroll:
                return value.partyId && value.controller && value.targetPlayer
                    && (!value.helper || value.controller != value.targetPlayer);
            case PartyCommandKind::Leave:
                return !value.partyId && !value.controller && value.targetPlayer && !value.helper;
            case PartyCommandKind::Dissolve:
                return !value.partyId && !value.controller && !value.targetPlayer && !value.helper;
            case PartyCommandKind::Resume:
                return !value.partyId && !value.controller && !value.targetPlayer;
            case PartyCommandKind::TransferController:
                return !value.partyId && value.controller && !value.targetPlayer && !value.helper;
        }
        return false;
    }
    bool validPersonalDialogue(const ReliablePersonalDialogue& v) noexcept
    {
        if (v.encounter)
        {
            const auto& e = *v.encounter;
            const bool hasPartyOrScope = e.partyId || e.partyRevision || e.controller || e.controllerRevision
                || e.physicalScope > 1 || e.helper || e.separated;
            if (!e.reference || !e.life || (!e.waitSince && !e.reservedLife && !hasPartyOrScope)
                || bool(e.waitSince) != bool(e.respawnTick) || !e.physicalScope
                || (e.partyId ? (!e.partyRevision || !e.controllerRevision) : (e.controller || e.helper))
                || !textValid(e.sourceName, 128)) return false;
        }
        if (!v.story || bool(v.speaker) != bool(v.life) || bool(v.revision) != bool(v.command)
            || !textValid(v.topic, 128) || !textValid(v.response, 4096) || v.choices.size() > 8 || v.quests.size() > 64
            || v.entries.size() > 64 || v.topics.size() > 64 || v.messages.size() > 8
            || (v.goodbye && !v.choices.empty()))
            return false;
        for (size_t i = 0; i < v.choices.size(); ++i)
            if (v.choices[i].id < 0 || !textValid(v.choices[i].text, 256, false)
                || std::ranges::any_of(
                    std::span(v.choices).first(i), [&](const auto& c) { return c.id == v.choices[i].id; }))
                return false;
        if (v.revision && (!v.speaker || v.topic.empty()))
            return false;
        if (!v.revision
            && (v.speaker || !v.topic.empty() || !v.choices.empty() || !v.response.empty() || !v.messages.empty()
                || v.goodbye || v.speakerTopics.has_value()))
            return false;
        if (v.speakerTopics)
        {
            if (v.speakerTopics->size() > MaximumSpeakerTopics)
                return false;
            for (size_t i = 0; i < v.speakerTopics->size(); ++i)
            {
                const auto& entry = (*v.speakerTopics)[i];
                if (!entry.story || entry.flags > 3 || !textValid(entry.topic, 128, false)
                    || std::ranges::any_of(std::span(*v.speakerTopics).first(i), [&](const auto& prior) {
                        return asciiCiEqual(prior.topic, entry.topic);
                    }))
                    return false;
            }
        }
        for (size_t i = 0; i < v.quests.size(); ++i)
            if (!textValid(v.quests[i].topic, 128, false)
                || std::ranges::any_of(
                    std::span(v.quests).first(i), [&](const auto& q) { return q.topic == v.quests[i].topic; }))
                return false;
        size_t journalBytes = 0;
        for (size_t i = 0; i < v.entries.size(); ++i)
        {
            const auto& e = v.entries[i];
            journalBytes += e.text.size();
            if (!textValid(v.entries[i].topic, 128, false) || !textValid(v.entries[i].info, 128, false)
                || !textValid(e.text, 4096) || journalBytes > 16384
                || e.day < 0 || e.month < 0 || e.month >= 12 || e.dayOfMonth < 1 || e.dayOfMonth > 31
                || std::ranges::any_of(std::span(v.entries).first(i), [&](const auto& prior) {
                    return prior.topic == e.topic && prior.info == e.info; })
                || std::ranges::none_of(v.quests, [&](const auto& q) { return q.topic == v.entries[i].topic; }))
                return false;
        }
        for (size_t i = 0; i < v.topics.size(); ++i)
            if (!textValid(v.topics[i], 128, false)
                || std::ranges::find(std::span(v.topics).first(i), v.topics[i]) != std::span(v.topics).first(i).end())
                return false;
        for (const auto& m : v.messages)
            if (!textValid(m, 256))
                return false;
        return true;
    }
    std::vector<std::byte> encodeClientDialogueIntent(const ClientDialogueIntent& v)
    {
        if (!validDialogueIntent(v.intent))
            return {};
        Writer w;
        for (auto n : { v.sessionId.value(), v.sessionGeneration.value(), v.commandSequence.value(),
                 v.commandId.value(), v.observedCanonicalRevision.value() })
            w.word(n);
        intent(w, v.intent);
        return std::move(w.bytes);
    }
    std::optional<ClientDialogueIntent> decodeClientDialogueIntent(std::span<const std::byte> bytes)
    try
    {
        Reader r(bytes, 256);
        ClientDialogueIntent v{ r.strong<SessionId>(), r.strong<SessionGeneration>(), r.strong<CommandSequence>(),
            r.strong<CommandId>(), r.strong<CanonicalRevision>(), {} };
        v.intent = { r.word(), r.word(), r.word(), r.word(), r.string(128), r.integer() };
        if (!r.bytes.empty() || !validDialogueIntent(v.intent))
            return {};
        return v;
    }
    catch (...)
    {
        return {};
    }
    std::vector<std::byte> encodeClientPartyCommand(const ClientPartyCommand& v)
    {
        if (!validPartyIntent(v.intent))
            return {};
        Writer w;
        for (auto n : { v.sessionId.value(), v.sessionGeneration.value(), v.commandSequence.value(),
                 v.commandId.value(), v.observedCanonicalRevision.value(), v.intent.story, v.intent.partyId,
                 v.intent.controller, v.intent.targetPlayer })
            w.word(n);
        w.bytes.push_back(std::byte(static_cast<std::uint8_t>(v.intent.kind)));
        w.bytes.push_back(std::byte(v.intent.helper ? 1u : 0u));
        return std::move(w.bytes);
    }
    std::optional<ClientPartyCommand> decodeClientPartyCommand(std::span<const std::byte> bytes)
    try
    {
        Reader r(bytes, 128);
        ClientPartyCommand v{ r.strong<SessionId>(), r.strong<SessionGeneration>(), r.strong<CommandSequence>(),
            r.strong<CommandId>(), r.strong<CanonicalRevision>(), {} };
        v.intent.story = r.word();
        v.intent.partyId = r.word();
        v.intent.controller = r.word();
        v.intent.targetPlayer = r.word();
        if (r.bytes.size() != 2)
            return {};
        const auto kindValue = std::to_integer<std::uint8_t>(r.bytes[0]);
        const auto helperValue = std::to_integer<std::uint8_t>(r.bytes[1]);
        if (kindValue < 1 || kindValue > 5 || helperValue > 1)
            return {};
        v.intent.kind = static_cast<PartyCommandKind>(kindValue);
        v.intent.helper = helperValue != 0;
        if (!validPartyIntent(v.intent))
            return {};
        return v;
    }
    catch (...)
    {
        return {};
    }
    std::vector<std::byte> encodeReliablePersonalDialogue(const ReliablePersonalDialogue& v)
    {
        if (!validPersonalDialogue(v))
            return {};
        const bool partyStatus = v.encounter
            && (v.encounter->partyId || v.encounter->partyRevision || v.encounter->controller
                || v.encounter->controllerRevision || v.encounter->physicalScope > 1 || v.encounter->helper
                || v.encounter->separated);
        const unsigned version = v.speakerTopics.has_value() ? 6u : v.goodbye ? 5u : partyStatus ? 4u : v.encounter ? 3u : 2u;
        Writer w(version);
        for (auto n : { v.targetSessionId.value(), v.targetSessionGeneration.value(), v.serverTick.value(),
                 v.canonicalRevision.value(), v.story, v.revision, v.speaker, v.life, v.command })
            w.word(n);
        w.string(v.topic);
        w.string(v.response);
        w.word(v.choices.size());
        for (const auto& c : v.choices)
        {
            w.string(c.text);
            w.word(std::bit_cast<uint32_t>(c.id));
        }
        w.word(v.quests.size());
        for (const auto& q : v.quests)
        {
            w.string(q.topic);
            w.word(std::bit_cast<uint32_t>(q.index));
            w.word(q.finished);
        }
        w.word(v.entries.size());
        for (const auto& e : v.entries)
        {
            w.string(e.topic);
            w.string(e.info);
            w.string(e.text);
            w.word(std::bit_cast<uint32_t>(e.day));
            w.word(std::bit_cast<uint32_t>(e.month));
            w.word(std::bit_cast<uint32_t>(e.dayOfMonth));
        }
        w.word(v.topics.size());
        for (const auto& t : v.topics)
            w.string(t);
        w.word(v.messages.size());
        for (const auto& m : v.messages)
            w.string(m);
        if (version >= 5u)
        {
            w.word(v.encounter.has_value());
            if (v.encounter)
            {
                const auto& e = *v.encounter;
                for (auto n : {e.reference, e.life, e.waitSince, e.respawnTick, e.reservedLife}) w.word(n);
                w.string(e.sourceName);
                w.word(partyStatus);
                if (partyStatus)
                {
                    for (auto n : {e.partyId, e.partyRevision, e.controller, e.controllerRevision, e.physicalScope})
                        w.word(n);
                    w.word(e.helper);
                    w.word(e.separated);
                }
            }
            w.word(v.goodbye);
            if (version == 6u)
            {
                w.word(v.speakerTopics->size());
                for (const auto& entry : *v.speakerTopics)
                {
                    w.string(entry.topic);
                    w.word(entry.story);
                    w.word(entry.flags);
                }
            }
        }
        else if (v.encounter)
        {
            const auto& e = *v.encounter;
            for (auto n : {e.reference, e.life, e.waitSince, e.respawnTick, e.reservedLife}) w.word(n);
            w.string(e.sourceName);
            if (partyStatus)
            {
                for (auto n : {e.partyId, e.partyRevision, e.controller, e.controllerRevision, e.physicalScope})
                    w.word(n);
                w.word(e.helper);
                w.word(e.separated);
            }
        }
        if (w.bytes.size() > MaximumPersonalDialogueBytes)
            return {};
        return std::move(w.bytes);
    }
    std::optional<ReliablePersonalDialogue> decodeReliablePersonalDialogue(std::span<const std::byte> bytes)
    try
    {
        const unsigned version = bytes.empty() ? 0u : std::to_integer<unsigned>(bytes[0]);
        if (version < 2 || version > 6)
            return {};
        Reader r(bytes, MaximumPersonalDialogueBytes, version);
        ReliablePersonalDialogue v{ r.strong<SessionId>(), r.strong<SessionGeneration>(), r.strong<ServerTick>(),
            r.strong<CanonicalRevision>() };
        v.story = r.word();
        v.revision = r.word();
        v.speaker = r.word();
        v.life = r.word();
        v.command = r.word();
        v.topic = r.string(128);
        v.response = r.string(4096);
        for (size_t n = r.count(8); n--;)
            v.choices.push_back({ r.string(256), r.integer() });
        for (size_t n = r.count(64); n--;)
        {
            auto t = r.string(128);
            auto i = r.integer();
            auto b = r.count(1);
            v.quests.push_back({ std::move(t), i, bool(b) });
        }
        for (size_t n = r.count(64); n--;)
            v.entries.push_back({ r.string(128), r.string(128), r.string(4096), r.integer(), r.integer(), r.integer() });
        for (size_t n = r.count(64); n--;)
            v.topics.push_back(r.string(128));
        for (size_t n = r.count(8); n--;)
            v.messages.push_back(r.string(256));
        if (version >= 5)
        {
            if (r.count(1))
            {
                DialogueEncounterStatus e{r.word(), r.word(), r.word(), r.word(), r.word(), r.string(128)};
                if (r.count(1))
                {
                    e.partyId = r.word();
                    e.partyRevision = r.word();
                    e.controller = r.word();
                    e.controllerRevision = r.word();
                    e.physicalScope = r.word();
                    e.helper = bool(r.count(1));
                    e.separated = bool(r.count(1));
                    if (!(e.partyId || e.partyRevision || e.controller || e.controllerRevision || e.physicalScope > 1
                            || e.helper || e.separated))
                        return {};
                }
                v.encounter = std::move(e);
            }
            v.goodbye = bool(r.count(1));
            if (version == 5 && !v.goodbye)
                return {};
            if (version == 6)
            {
                std::vector<DialogueAvailableTopic> topics;
                const size_t n = r.count(MaximumSpeakerTopics);
                topics.reserve(n);
                for (size_t i = 0; i < n; ++i)
                {
                    auto topicName = r.string(128);
                    const uint64_t storyId = r.word();
                    const uint8_t flags = static_cast<uint8_t>(r.count(3));
                    topics.push_back({ std::move(topicName), storyId, flags });
                }
                v.speakerTopics = std::move(topics);
            }
        }
        else if (version >= 3)
        {
            DialogueEncounterStatus e{r.word(), r.word(), r.word(), r.word(), r.word(), r.string(128)};
            if (version == 4)
            {
                e.partyId = r.word();
                e.partyRevision = r.word();
                e.controller = r.word();
                e.controllerRevision = r.word();
                e.physicalScope = r.word();
                e.helper = bool(r.count(1));
                e.separated = bool(r.count(1));
                if (!(e.partyId || e.partyRevision || e.controller || e.controllerRevision || e.physicalScope > 1
                        || e.helper || e.separated))
                    return {};
            }
            v.encounter = std::move(e);
        }
        if (!r.bytes.empty() || !validPersonalDialogue(v))
            return {};
        return v;
    }
    catch (...)
    {
        return {};
    }
}
