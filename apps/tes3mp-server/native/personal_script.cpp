#include "personal_script.hpp"
#include <algorithm>
#include <apps/openmw/mwdialogue/filter.hpp>
#include <apps/openmw/mwdialogue/keywordsearch.hpp>
#include <apps/openmw/mwmechanics/npcstats.hpp>
#include <apps/openmw/mwmechanics/disposition.hpp>
#include <apps/openmw/mwscript/interpretercontext.hpp>
#include <apps/openmw/mwscript/scriptstate.hpp>
#include <apps/openmw/mwscript/referencestate.hpp>
#include <apps/openmw/mwscript/referencestaterouter.hpp>
#include <apps/openmw/mwscript/miscextensions.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <apps/openmw/mwworld/class.hpp>
#include <apps/openmw/mwworld/esmstore.hpp>
#include <apps/openmw/mwworld/inventoryitem.hpp>
#include <bit>
#include <cmath>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/loadacti.hpp>
#include <components/esm3/loadcont.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadfact.hpp>
#include <components/interpreter/defines.hpp>
#include <components/interpreter/interpreter.hpp>
#include <components/interpreter/installopcodes.hpp>
#include <limits>
#include <source_location>
#include <sstream>
#include <unordered_set>

namespace TES3MP::Native
{
    namespace
    {
        struct EncounterPreparationRequired {};
        constexpr uint64_t CanonicalMagic = 0x5254535054335354; // TS3PSTR: unified personal script/dialogue/party state.
        void require(bool value, std::source_location location = std::source_location::current())
        {
            if (!value)
                throw std::invalid_argument(
                    "Invalid or incompatible personal script state at line " + std::to_string(location.line()));
        }
        void word(std::vector<char>& bytes, uint64_t value)
        { for (size_t i = 0; i < 8; ++i) bytes.push_back(static_cast<char>(value >> (8 * i))); }
        struct Cursor
        {
            std::span<const char> bytes;
            std::span<const char> take(size_t count)
            { require(count <= bytes.size()); auto result = bytes.first(count); bytes = bytes.subspan(count); return result; }
            uint64_t word()
            {
                uint64_t result = 0; auto value = take(8);
                for (size_t i = 0; i < 8; ++i) result |= uint64_t(static_cast<unsigned char>(value[i])) << (8 * i);
                return result;
            }
        };
        void ref(std::vector<char>& bytes, const ESM::RefId& id)
        {
            const std::string_view name = id.empty() ? std::string_view{} : id.getRefIdString();
            require(name.size() <= MWScript::WorldScript::MaximumNameBytes && name.find('\0') == std::string_view::npos);
            word(bytes, name.size()); bytes.insert(bytes.end(), name.begin(), name.end());
        }
        ESM::RefId ref(Cursor& cursor)
        {
            const auto count = cursor.word(); require(count <= MWScript::WorldScript::MaximumNameBytes);
            const auto bytes = cursor.take(size_t(count));
            require(std::ranges::find(bytes, '\0') == bytes.end());
            return ESM::RefId::stringRefId(std::string_view(bytes.data(), bytes.size()));
        }
        void progression(std::vector<char>& bytes, const PersonalScripts::Instance& state, bool journalText)
        {
            ref(bytes, state.lastTopic); ref(bytes, state.lastInfo); word(bytes, std::bit_cast<uint32_t>(state.lastChoice));
            word(bytes, state.dialogue.quests.size());
            for (const auto& quest : state.dialogue.quests)
            { ref(bytes, quest.mTopic); word(bytes, std::bit_cast<uint32_t>(quest.mState)); word(bytes, quest.mFinished); }
            word(bytes, state.dialogue.entries.size());
            for (const auto& entry : state.dialogue.entries)
            {
                ref(bytes, entry.topic); ref(bytes, entry.info);
                if (journalText)
                {
                    word(bytes, entry.text.size()); bytes.insert(bytes.end(), entry.text.begin(), entry.text.end());
                    word(bytes, entry.stamp.day); word(bytes, entry.stamp.month); word(bytes, entry.stamp.dayOfMonth);
                }
            }
            word(bytes, state.dialogue.topics.size());
            for (const auto& topic : state.dialogue.topics) ref(bytes, topic);
        }
        void progression(Cursor& cursor, PersonalScripts::Instance* state, bool journalText)
        {
            const auto topic = ref(cursor), lastInfo = ref(cursor); const auto choice = cursor.word(); require(choice <= UINT32_MAX);
            if (state) { state->lastTopic = topic; state->lastInfo = lastInfo; state->lastChoice = std::bit_cast<int32_t>(uint32_t(choice)); }
            auto count = cursor.word(); require(count <= MWScript::DialogueState::MaximumRecords);
            for (size_t i = 0; i < count; ++i)
            {
                auto id = ref(cursor); const auto index = cursor.word(), finished = cursor.word();
                require(index <= UINT32_MAX && finished <= 1);
                if (state) state->dialogue.quests.push_back({id, std::bit_cast<int32_t>(uint32_t(index)), static_cast<unsigned char>(finished)});
            }
            count = cursor.word(); require(count <= MWScript::DialogueState::MaximumEntries);
            size_t textBytes = 0;
            for (size_t i = 0; i < count; ++i)
            {
                auto id = ref(cursor), info = ref(cursor);
                MWScript::DialogueState::Entry entry{id, info};
                if (journalText)
                {
                    const auto size = cursor.word(); require(size <= MWScript::DialogueState::MaximumTextBytes);
                    textBytes += size; require(textBytes <= MWScript::DialogueState::MaximumJournalTextBytes);
                    const auto text = cursor.take(size); require(std::ranges::find(text, '\0') == text.end());
                    const auto day = cursor.word(), month = cursor.word(), dayOfMonth = cursor.word();
                    require(day <= INT32_MAX && month < 12 && dayOfMonth <= 31);
                    entry.stamp = {int(day), int(month), int(dayOfMonth)}; require(entry.stamp.valid());
                    if (state) entry.text.assign(text.data(), text.size());
                }
                if (state) state->dialogue.entries.push_back(std::move(entry));
            }
            count = cursor.word(); require(count <= MWScript::DialogueState::MaximumRecords);
            for (size_t i = 0; i < count; ++i) { auto id = ref(cursor); if (state) state->dialogue.topics.push_back(id); }
        }
        void conversation(std::vector<char>& bytes, const PersonalScripts::Instance& state)
        {
            word(bytes, state.dialogueRevision);
            word(bytes, state.dialogueCommand);
            const auto& request = state.dialogueRequest;
            for (auto value : { request.story, request.speaker, request.life, request.revision })
                word(bytes, value);
            ref(bytes, ESM::RefId::stringRefId(request.topic));
            word(bytes, std::bit_cast<uint32_t>(request.choice));
            word(bytes, state.choices.size());
            for (const auto& choice : state.choices)
            {
                word(bytes, choice.text.size());
                bytes.insert(bytes.end(), choice.text.begin(), choice.text.end());
                word(bytes, std::bit_cast<uint32_t>(choice.id));
            }
            word(bytes, state.talkedSpeakers.size());
            for (auto speaker : state.talkedSpeakers)
                word(bytes, speaker);
        }
        void conversation(Cursor& cursor, PersonalScripts::Instance* state)
        {
            const auto revision = cursor.word(), command = cursor.word();
            DialogueIntent request{ cursor.word(), cursor.word(), cursor.word(), cursor.word(), ref(cursor).toString(),
                -1 };
            const auto choice = cursor.word();
            require(choice <= UINT32_MAX);
            request.choice = std::bit_cast<int32_t>(uint32_t(choice));
            if (state)
            {
                state->dialogueRevision = revision;
                state->dialogueCommand = command;
                state->dialogueRequest = request;
            }
            auto count = cursor.word();
            require(count <= 8);
            for (size_t i = 0; i < count; ++i)
            {
                const auto size = cursor.word();
                require(size && size <= 256);
                const auto text = cursor.take(size);
                require(std::ranges::find(text, '\0') == text.end());
                const auto id = cursor.word();
                require(id <= INT32_MAX);
                if (state)
                    state->choices.push_back({ std::string(text.data(), text.size()), int(id) });
            }
            count = cursor.word();
            require(count <= 64);
            for (size_t i = 0; i < count; ++i)
            {
                const auto id = cursor.word();
                require(id);
                if (state)
                    state->talkedSpeakers.push_back(id);
            }
        }
        void npcs(std::vector<char>& bytes, const PersonalScripts::Instance& state)
        {
            word(bytes, state.npcs.size());
            for (const auto& npc : state.npcs)
            {
                word(bytes, npc.reference); word(bytes, npc.life); ref(bytes, npc.record);
                word(bytes, std::bit_cast<uint32_t>(npc.disposition));
            }
        }
        void npcs(Cursor& cursor, PersonalScripts::Instance* state)
        {
            const auto count = cursor.word(); require(count <= PersonalScripts::MaximumNpcsPerStory);
            for (size_t i = 0; i < count; ++i)
            {
                PersonalScripts::Instance::Npc npc{cursor.word(), cursor.word(), ref(cursor)};
                const auto disposition = cursor.word(); require(disposition <= UINT32_MAX);
                npc.disposition = std::bit_cast<int32_t>(uint32_t(disposition));
                require(bool(npc.reference) == bool(npc.life) && !npc.record.empty());
                if (state) state->npcs.push_back(std::move(npc));
            }
        }
        struct Bank final : MWScript::ScriptState
        {
            const MWScript::ExecutionContext& expected;
            std::vector<const SharedWorldScript*> scripts;
            std::vector<MWScript::GlobalScriptDesc> instances;
            const MWWorld::ESMStore* stockContent = nullptr;
            bool allowStockStartScript = false;
            std::vector<std::pair<ESM::RefId, MWScript::GlobalScriptDesc>> stockEphemeral;
            Compiler::Locals stockEmptyLocals;
            Bank(const MWScript::ExecutionContext& execution, const PersonalScripts::Definition& definition,
                const PersonalScripts::Instance& state, const MWWorld::ESMStore* stockStore = nullptr)
                : expected(execution), scripts{definition.script.get()}, stockContent(stockStore)
            {
                for (const auto& member : definition.members) scripts.push_back(member.script.get());
                instances.reserve(scripts.size());
                if (stockContent) stockEphemeral.reserve(8);
                for (size_t i = 0; i < scripts.size(); ++i)
                {
                    const auto& member = i ? state.members[i - 1] : state.runtime;
                    auto& descriptor = instances.emplace_back();
                    descriptor.mLocals = MWScript::Locals::restore(member.runtime.script.mLocals,
                        member.runtime.script.mId, scripts[i]->declarations());
                    descriptor.mRunning = member.runtime.script.mRunning;
                }
            }
            Binding resolve(const MWScript::ExecutionContext& execution, const ESM::RefId& id) override
            {
                require(execution == expected);
                for (size_t i = 0; i < instances.size(); ++i)
                    if (instances[i].mLocals.getScriptId() == id) return {instances[i], scripts[i]->declarations()};
                if (allowStockStartScript && stockContent && stockContent->get<ESM::Script>().search(id))
                {
                    for (auto& [eid, desc] : stockEphemeral)
                        if (eid == id) return {desc, stockEmptyLocals};
                    require(stockEphemeral.size() < 8);
                    auto& added = stockEphemeral.emplace_back(id, MWScript::GlobalScriptDesc{});
                    added.second.mLocals = MWScript::Locals::restore({}, id, stockEmptyLocals);
                    return {added.second, stockEmptyLocals};
                }
                throw std::invalid_argument("Script lacks character/story bank ownership");
            }
            void write(PersonalScripts::Instance& state) const
            {
                for (size_t i = 0; i < scripts.size(); ++i)
                {
                    auto& member = i ? state.members[i - 1] : state.runtime;
                    member.runtime.script.mRunning = instances[i].mRunning;
                    member.runtime.script.mLocals.mVariables.clear();
                    require(instances[i].mLocals.write(member.runtime.script.mLocals, scripts[i]->declarations()));
                }
            }
        };
        struct FilterContext final : MWScript::InterpreterContext
        {
            const std::vector<ESM::Global>& globals;
            const std::string_view cellName;
            const std::optional<std::string_view> customClassName;
            const Interpreter::Context* journalGlobals = nullptr;
            std::span<const ESM::Global> readOnlyGlobals;
            std::span<const PersonalScripts::Instance> peerStories;
            uint64_t peerCharacter = 0;
            FilterContext(const MWScript::ExecutionContext& execution, const MWWorld::ESMStore& content,
                const MWScript::ReferenceResolver& resolver, Bank& bank, MWScript::DialogueState& dialogue,
                const std::vector<ESM::Global>& values, MWMechanics::NpcStats* playerStats, std::string_view cell,
                std::optional<std::string_view> customClass, MWScript::ReferenceState* referenceState = nullptr)
                : InterpreterContext(nullptr, execution, content, resolver, playerStats, &bank, &dialogue, nullptr, referenceState)
                , globals(values), cellName(cell), customClassName(customClass) {}
            std::optional<std::variant<int, float>> getDialogueLocal(
                const ESM::RefId& id, std::string_view name) const override
            {
                if (peerCharacter)
                {
                    const auto lookup = [&](const ESM::GlobalScript& gs)
                        -> std::optional<std::optional<std::variant<int, float>>> {
                        if (gs.mId != id) return std::nullopt;
                        for (const auto& [varName, varVal] : gs.mLocals.mVariables)
                            if (Misc::StringUtils::ciEqual(varName, name))
                            {
                                if (varVal.getType() == ESM::VT_Float)
                                    return std::optional<std::variant<int, float>>(varVal.getFloat());
                                return std::optional<std::variant<int, float>>(varVal.getInteger());
                            }
                        return std::optional<std::variant<int, float>>{};
                    };
                    for (const auto& peer : peerStories)
                    {
                        if (peer.last.character != peerCharacter) continue;
                        if (const auto found = lookup(peer.runtime.runtime.script)) return *found;
                        for (const auto& member : peer.members)
                            if (const auto found = lookup(member.runtime.script)) return *found;
                    }
                }
                return InterpreterContext::getDialogueLocal(id, name);
            }
            std::string_view getPCClass() const override
            {
                if (!customClassName) return InterpreterContext::getPCClass();
                require(getPlayer().get<ESM::NPC>()->mBase->mClass.empty());
                return *customClassName;
            }
            std::string_view getCurrentCellName() const override { return cellName; }
            std::vector<std::string> getGlobals() const override
            {
                if (journalGlobals) return journalGlobals->getGlobals();
                std::vector<std::string> names;
                for (const auto& value : globals) names.emplace_back(value.mId.getRefIdString());
                for (const auto& value : readOnlyGlobals)
                    if (std::ranges::find(globals, value.mId, &ESM::Global::mId) == globals.end())
                        names.emplace_back(value.mId.getRefIdString());
                return names;
            }
            const ESM::Variant& global(std::string_view id) const
            {
                auto found = std::ranges::find(globals, ESM::RefId::stringRefId(id), &ESM::Global::mId);
                if (found != globals.end()) return found->mValue;
                const auto borrowed = std::ranges::find(readOnlyGlobals, ESM::RefId::stringRefId(id), &ESM::Global::mId);
                require(borrowed != readOnlyGlobals.end()); return borrowed->mValue;
            }
            char getGlobalType(std::string_view id) const override
            {
                if (journalGlobals) return journalGlobals->getGlobalType(id);
                auto found = std::ranges::find(globals, ESM::RefId::stringRefId(id), &ESM::Global::mId);
                const auto borrowed = std::ranges::find(readOnlyGlobals, ESM::RefId::stringRefId(id), &ESM::Global::mId);
                if (found == globals.end() && borrowed == readOnlyGlobals.end()) return ' ';
                const auto& value = found != globals.end() ? found->mValue : borrowed->mValue;
                return value.getType() == ESM::VT_Float ? 'f' : value.getType() == ESM::VT_Short ? 's' : 'l';
            }
            int getGlobalShort(std::string_view id) const override
            { return journalGlobals ? journalGlobals->getGlobalShort(id) : global(id).getInteger(); }
            int getGlobalLong(std::string_view id) const override
            { return journalGlobals ? journalGlobals->getGlobalLong(id) : global(id).getInteger(); }
            float getGlobalFloat(std::string_view id) const override
            { return journalGlobals ? journalGlobals->getGlobalFloat(id) : global(id).getFloat(); }
        };
        struct JournalText final : MWScript::DialogueState::JournalText
        {
            const FilterContext& snapshot;
            explicit JournalText(const FilterContext& value, MWScript::DialogueState::Stamp date) : snapshot(value)
            { stamp = date; }
            std::string expand(std::string_view source, Interpreter::Context& globals) const override
            {
                auto context = snapshot;
                context.journalGlobals = &globals;
                return Interpreter::fixDefinesDialog(source, context, MWScript::DialogueState::MaximumTextBytes);
            }
        };
        void context(std::vector<char>& bytes, const MWScript::ExecutionContext& value)
        {
            for (const auto field : {value.campaign, value.story, value.physicalScope, value.character,
                value.sourceReference, value.sourceLife, value.invocation, value.causalEvent}) word(bytes, field);
        }
        MWScript::ExecutionContext context(Cursor& cursor)
        {
            using Context = MWScript::ExecutionContext;
            return {Context::Ownership::Character, cursor.word(), cursor.word(), cursor.word(), cursor.word(),
                cursor.word(), cursor.word(), cursor.word(), cursor.word()};
        }
        void sourceWait(std::vector<char>& bytes, const PersonalScripts::Instance& state)
        {
            word(bytes, state.clockTicks); word(bytes, bool(state.sourceWait));
            if (!state.sourceWait) return;
            const auto& wait = *state.sourceWait;
            context(bytes, wait.invocation); ref(bytes, wait.script);
            word(bytes, std::bit_cast<uint32_t>(wait.instruction));
            word(bytes, wait.sinceTick); word(bytes, wait.respawnTick); word(bytes, wait.reason);
        }
        void sourceWait(Cursor& cursor, PersonalScripts::Instance* state)
        {
            const auto clock = cursor.word(), present = cursor.word(); require(present <= 1);
            if (state) state->clockTicks = clock;
            if (!present) return;
            PersonalScripts::Instance::SourceWait wait;
            wait.invocation = context(cursor); wait.script = ref(cursor);
            const auto instruction = cursor.word(); require(instruction <= INT32_MAX);
            wait.instruction = int(instruction); wait.sinceTick = cursor.word();
            wait.respawnTick = cursor.word(); wait.reason = cursor.word();
            require(wait.reason == 1 && wait.sinceTick && wait.invocation.sourceReference && wait.invocation.sourceLife);
            wait.invocation.validate();
            if (state) state->sourceWait = std::move(wait);
        }
    }

    namespace
    {
        void activity(std::vector<char>& bytes, const PersonalScripts::Instance& state, bool npcBanks = false)
        {
            word(bytes, bool(state.activity));
            if (!state.activity) return;
            const auto& a = *state.activity;
            word(bytes, a.escort); word(bytes, a.completed);
            for (float v : a.destination) word(bytes, std::bit_cast<uint32_t>(v));
            word(bytes, std::bit_cast<uint32_t>(a.destinationTimer));
            word(bytes, std::bit_cast<uint32_t>(a.followDistance));
            word(bytes, std::bit_cast<uint32_t>(a.walkSpeed));
            word(bytes, a.tick); word(bytes, a.steps); word(bytes, a.actorImage.size());
            bytes.insert(bytes.end(), a.actorImage.begin(), a.actorImage.end());
            if (npcBanks)
            {
                word(bytes, std::bit_cast<uint32_t>(a.packageType));
                ref(bytes, a.destinationCell);
                word(bytes, bool(a.wander));
                if (a.wander)
                {
                    word(bytes, a.wander->mDistance); word(bytes, a.wander->mDuration);
                    word(bytes, a.wander->mTimeOfDay); word(bytes, a.wander->mShouldRepeat);
                    for (auto idle : a.wander->mIdle) word(bytes, idle);
                }
            }
        }
        void activity(Cursor& input, PersonalScripts::Instance* state, bool npcBanks = false)
        {
            const auto present = input.word(); require(present <= 1);
            if (!present) return;
            PersonalScripts::Instance::Activity a;
            const auto escort = input.word(), complete = input.word(); require(escort <= 1 && complete <= 1);
            a.escort = escort; a.completed = complete;
            const auto real = [&] { const auto bits = input.word(); require(bits <= UINT32_MAX); return std::bit_cast<float>(uint32_t(bits)); };
            for (auto& v : a.destination) v = real();
            a.destinationTimer = real(); a.followDistance = real(); a.walkSpeed = real(); a.tick = input.word(); a.steps = input.word();
            const auto size = input.word(); require(size <= 65536);
            const auto image = input.take(size);
            if (npcBanks)
            {
                const auto pkgBits = input.word(); require(pkgBits <= UINT32_MAX);
                a.packageType = std::bit_cast<int32_t>(uint32_t(pkgBits));
                a.destinationCell = ref(input);
                const auto wander = input.word(); require(wander <= 1);
                if (wander)
                {
                    const auto range = input.word(), duration = input.word(), time = input.word(), repeat = input.word();
                    require(range <= INT16_MAX && duration <= 720 && time <= 23 && repeat <= 1);
                    a.wander = ESM::AIWander{int16_t(range), int16_t(duration), uint8_t(time), {}, uint8_t(repeat)};
                    for (auto& idle : a.wander->mIdle) { const auto v = input.word(); require(v <= 255); idle = uint8_t(v); }
                }
                require(a.packageType >= -1 && a.packageType <= 3
                    && (a.destinationCell.empty() || a.packageType == 2 || a.packageType == 3));
            }
            require(a.steps <= a.tick && (!a.steps || size) && (!a.completed || a.steps));
            // Validate scalars on the preflight pass without allocating the physics image.
            const auto steps = a.steps; const auto completed = a.completed;
            a.steps = 0; a.completed = false; a.validate(); a.steps = steps; a.completed = completed;
            if (state) { a.actorImage.assign(image.begin(), image.end()); state->activity = std::move(a); }
        }
        void items(std::vector<char>& bytes, const PersonalScripts::Instance& state)
        {
            const auto writeBalances = [&](const std::vector<PersonalScripts::ItemBalance>& balances) {
                word(bytes, balances.size());
                for (const auto& entry : balances)
                {
                    ref(bytes, entry.item);
                    word(bytes, std::bit_cast<uint32_t>(entry.count));
                }
            };
            writeBalances(state.playerItems);
            writeBalances(state.npcItems);
            word(bytes, state.itemReceipts.size());
            for (const auto& receipt : state.itemReceipts)
            {
                word(bytes, receipt.scope);
                word(bytes, receipt.sourceKind);
                word(bytes, receipt.sourceId);
                word(bytes, receipt.step);
                word(bytes, receipt.playerTarget);
                word(bytes, receipt.addition);
                ref(bytes, receipt.item);
                word(bytes, std::bit_cast<uint32_t>(receipt.count));
            }
        }
        void items(Cursor& input, PersonalScripts::Instance* state)
        {
            const auto readBalances = [&](std::vector<PersonalScripts::ItemBalance>* target) {
                const auto count = input.word();
                require(count <= PersonalScripts::MaximumTrackedItemsPerStory);
                for (size_t i = 0; i < count; ++i)
                {
                    const auto id = ref(input);
                    const auto rawCount = input.word();
                    require(!id.empty() && rawCount <= uint64_t(PersonalScripts::MaximumItemTransferCount));
                    if (target) target->push_back({id, int(rawCount)});
                }
            };
            readBalances(state ? &state->playerItems : nullptr);
            readBalances(state ? &state->npcItems : nullptr);
            const auto receiptCount = input.word();
            require(receiptCount <= PersonalScripts::MaximumItemReceiptsPerStory);
            for (size_t i = 0; i < receiptCount; ++i)
            {
                PersonalScripts::ItemReceipt receipt;
                receipt.scope = input.word();
                receipt.sourceKind = input.word();
                receipt.sourceId = input.word();
                receipt.step = input.word();
                const auto playerTarget = input.word(), addition = input.word();
                require(playerTarget <= 1 && addition <= 1);
                receipt.playerTarget = playerTarget;
                receipt.addition = addition;
                receipt.item = ref(input);
                const auto rawCount = input.word();
                require(!receipt.item.empty() && rawCount >= 1
                    && rawCount <= uint64_t(PersonalScripts::MaximumItemTransferCount));
                receipt.count = int(rawCount);
                if (state) state->itemReceipts.push_back(std::move(receipt));
            }
        }
        void party(std::vector<char>& bytes, const PersonalScripts::Instance& state)
        {
            const auto& p = state.party;
            for (const uint64_t v : {p.partyId, p.partyRevision, p.controller, p.controllerRevision,
                     uint64_t(p.helper), uint64_t(p.suspended), uint64_t(p.separated),
                     p.sharedScope, p.encounterReference, p.encounterLife,
                     p.stepPartyId, p.stepPartyRevision, p.stepController, p.stepControllerRevision})
                word(bytes, v);
            word(bytes, p.stepParticipants.size());
            for (const uint64_t c : p.stepParticipants) word(bytes, c);
            word(bytes, p.helperLives.size());
            for (const uint64_t l : p.helperLives) word(bytes, l);
            word(bytes, state.rewardReceipts.size());
            for (const auto& r : state.rewardReceipts)
            {
                for (const uint64_t v : {r.occurrence, r.effect, r.recipient, r.partyId, r.sourceKind, r.sourceId})
                    word(bytes, v);
                ref(bytes, r.topic);
                ref(bytes, r.info);
                ref(bytes, r.item);
                word(bytes, std::bit_cast<uint32_t>(r.count));
            }
        }
        void party(Cursor& input, PersonalScripts::Instance* state)
        {
            PersonalScripts::PartyState p;
            p.partyId = input.word();
            p.partyRevision = input.word();
            p.controller = input.word();
            p.controllerRevision = input.word();
            const auto helper = input.word(), suspended = input.word(), separated = input.word();
            require(helper <= 1 && suspended <= 1 && separated <= 1);
            p.helper = helper;
            p.suspended = suspended;
            p.separated = separated;
            p.sharedScope = input.word();
            p.encounterReference = input.word();
            p.encounterLife = input.word();
            p.stepPartyId = input.word();
            p.stepPartyRevision = input.word();
            p.stepController = input.word();
            p.stepControllerRevision = input.word();
            const auto participantCount = input.word();
            require(participantCount <= PersonalScripts::MaximumPartyMembers);
            for (size_t i = 0; i < participantCount; ++i)
            {
                const auto c = input.word();
                require(c != 0);
                if (state) p.stepParticipants.push_back(c);
            }
            const auto helperLivesCount = input.word();
            require(helperLivesCount <= PersonalScripts::MaximumLifeEvents);
            uint64_t prevLife = 0;
            for (size_t i = 0; i < helperLivesCount; ++i)
            {
                const auto l = input.word();
                require(l > prevLife && l <= PersonalScripts::MaximumLifeEvents);
                prevLife = l;
                if (state) p.helperLives.push_back(l);
            }
            if (state) state->party = std::move(p);
            const auto receiptCount = input.word();
            require(receiptCount <= PersonalScripts::MaximumRewardReceiptsPerStory);
            for (size_t i = 0; i < receiptCount; ++i)
            {
                PersonalScripts::RewardReceipt r;
                r.occurrence = input.word();
                r.effect = input.word();
                r.recipient = input.word();
                r.partyId = input.word();
                r.sourceKind = input.word();
                r.sourceId = input.word();
                r.topic = ref(input);
                r.info = ref(input);
                r.item = ref(input);
                const auto rawCount = input.word();
                require(r.occurrence >= 1 && r.effect >= 1 && r.recipient != 0
                    && (r.sourceKind == 1 || r.sourceKind == 2) && r.sourceId != 0
                    && !r.item.empty() && rawCount >= 1
                    && rawCount <= uint64_t(PersonalScripts::MaximumItemTransferCount));
                r.count = int(rawCount);
                if (state) state->rewardReceipts.push_back(std::move(r));
            }
        }
        void foreignStates(std::vector<char>& bytes, const PersonalScripts::Instance& state)
        {
            word(bytes, state.foreignStates.size());
            for (const auto& f : state.foreignStates)
            {
                word(bytes, f.reference);
                ref(bytes, f.record);
                word(bytes, f.isContainer);
                word(bytes, f.disabled);
                word(bytes, f.forceSneak);
                word(bytes, f.items.size());
                for (const auto& item : f.items)
                {
                    ref(bytes, item.item);
                    word(bytes, uint64_t(item.count));
                }
                word(bytes, bool(f.relocation));
                if (f.relocation)
                {
                    for (float value : f.relocation->origin) word(bytes, std::bit_cast<uint32_t>(value));
                    for (float value : f.relocation->position) word(bytes, std::bit_cast<uint32_t>(value));
                    word(bytes, std::bit_cast<uint32_t>(f.relocation->yaw));
                }
                word(bytes, bool(f.activity));
                if (f.activity)
                {
                    const auto& a = *f.activity;
                    word(bytes, a.escort); word(bytes, a.completed);
                    for (float value : a.destination) word(bytes, std::bit_cast<uint32_t>(value));
                    word(bytes, std::bit_cast<uint32_t>(a.destinationTimer));
                    word(bytes, std::bit_cast<uint32_t>(a.followDistance));
                    word(bytes, std::bit_cast<uint32_t>(a.walkSpeed));
                    word(bytes, a.tick); word(bytes, a.steps);
                    word(bytes, a.actorImage.size());
                    bytes.insert(bytes.end(), a.actorImage.begin(), a.actorImage.end());
                    word(bytes, uint64_t(a.packageType + 1));
                    ref(bytes, a.destinationCell);
                    word(bytes, bool(a.wander));
                    if (a.wander)
                    {
                        word(bytes, uint64_t(a.wander->mDistance));
                        word(bytes, uint64_t(a.wander->mDuration));
                        word(bytes, uint64_t(a.wander->mTimeOfDay));
                        word(bytes, uint64_t(a.wander->mShouldRepeat));
                        for (auto idle : a.wander->mIdle) word(bytes, idle);
                    }
                }
            }
        }
        void foreignStates(Cursor& input, PersonalScripts::Instance* state)
        {
            const auto count = input.word();
            require(count <= PersonalScripts::MaximumForeignTargetsPerStory);
            const auto real = [&] {
                const auto bits = input.word();
                require(bits <= UINT32_MAX);
                return std::bit_cast<float>(uint32_t(bits));
            };
            for (size_t i = 0; i < count; ++i)
            {
                PersonalScripts::Instance::ForeignState f;
                f.reference = input.word();
                f.record = ref(input);
                const auto isCont = input.word();
                const auto isDis = input.word();
                const auto isSneak = input.word();
                require(f.reference != 0 && !f.record.empty() && isCont <= 1 && isDis <= 1 && isSneak <= 1
                    && (!isCont || !isSneak));
                f.isContainer = isCont != 0;
                f.disabled = isDis != 0;
                f.forceSneak = isSneak != 0;
                const auto itemCount = input.word();
                require(itemCount <= PersonalScripts::MaximumTrackedItemsPerStory);
                for (size_t j = 0; j < itemCount; ++j)
                {
                    const auto item = ref(input);
                    const auto rawCount = input.word();
                    require(!item.empty() && rawCount <= uint64_t(PersonalScripts::MaximumItemTransferCount));
                    if (state) f.items.push_back({item, int(rawCount)});
                }
                const auto hasReloc = input.word();
                require(hasReloc <= 1 && (!f.isContainer || !hasReloc));
                if (hasReloc)
                {
                    PersonalScripts::Instance::Relocation pose;
                    for (auto& value : pose.origin) value = real();
                    for (auto& value : pose.position) value = real();
                    pose.yaw = real();
                    pose.validate(true);
                    if (state) f.relocation = pose;
                }
                const auto hasAct = input.word();
                require(hasAct <= 1 && (!f.isContainer || !hasAct));
                if (hasAct)
                {
                    PersonalScripts::Instance::Activity act;
                    const auto escort = input.word(), completed = input.word();
                    require(escort <= 1 && completed <= 1);
                    act.escort = escort != 0; act.completed = completed != 0;
                    for (auto& value : act.destination) value = real();
                    act.destinationTimer = real();
                    act.followDistance = real();
                    act.walkSpeed = real();
                    act.tick = input.word(); act.steps = input.word();
                    const auto imgSize = input.word();
                    require(imgSize <= 65536);
                    const auto imgBytes = input.take(imgSize);
                    const auto rawPkg = input.word();
                    require(rawPkg <= 4);
                    act.packageType = int(rawPkg) - 1;
                    act.destinationCell = ref(input);
                    const auto hasWander = input.word();
                    require(hasWander <= 1);
                    if (hasWander)
                    {
                        const auto dist = input.word(), dur = input.word(), tod = input.word(), rep = input.word();
                        require(dist <= INT16_MAX && dur <= 720 && tod <= 23 && rep <= 1);
                        ESM::AIWander w{int16_t(dist), int16_t(dur), uint8_t(tod), {}, uint8_t(rep)};
                        for (auto& idle : w.mIdle) { const auto v = input.word(); require(v <= 255); idle = uint8_t(v); }
                        act.wander = w;
                    }
                    const auto savedSteps = act.steps; const auto savedCompleted = act.completed;
                    act.steps = 0; act.completed = false; act.validate();
                    act.steps = savedSteps; act.completed = savedCompleted;
                    if (state)
                    {
                        act.actorImage.assign(imgBytes.begin(), imgBytes.end());
                        f.activity = std::move(act);
                    }
                }
                if (state) state->foreignStates.push_back(std::move(f));
            }
        }
        void recordRewardReceipts(PersonalScripts::Instance& state,
            std::span<const PersonalScripts::Prepared::StagedItemTransfer> transfers, uint64_t occurrence,
            uint64_t partyId, uint64_t sourceKind, uint64_t sourceId, const ESM::RefId& topic, const ESM::RefId& info)
        {
            uint64_t effect = 0;
            for (const auto& transfer : transfers)
            {
                if (transfer.character != state.last.character || transfer.story != state.last.story
                    || !transfer.receipt.playerTarget || !transfer.receipt.addition)
                    continue;
                ++effect;
                require(state.rewardReceipts.size() < PersonalScripts::MaximumRewardReceiptsPerStory);
                require(std::ranges::none_of(state.rewardReceipts, [&](const auto& prior) {
                    return prior.sourceKind == sourceKind && prior.sourceId == sourceId
                        && prior.recipient == transfer.character && prior.effect == effect && prior.topic == topic
                        && (sourceKind == 1 ? prior.info == info : prior.item == transfer.receipt.item);
                }));
                state.rewardReceipts.push_back({occurrence, effect, transfer.character, partyId, sourceKind, sourceId,
                    topic, info, transfer.receipt.item, transfer.receipt.count});
            }
        }
        bool cellExists(const MWWorld::ESMStore& content, std::string_view name)
        {
            if (name.empty()) return false;
            const auto& cells = content.get<ESM::Cell>();
            if (cells.search(name) != nullptr) return true;
            for (auto it = cells.extBegin(); it != cells.extEnd(); ++it)
                if (Misc::StringUtils::ciEqual(it->mName, name)) return true;
            return false;
        }
        void validateInventoryItem(const MWWorld::ESMStore& content, const ESM::RefId& item);
        struct ForeignTargetAdapter final : MWScript::ReferenceState
        {
            MWScript::ExecutionContext expected;
            MWWorld::Ptr targetPtr;
            const MWScript::ReferenceResolver* resolver = nullptr;
            const MWWorld::ESMStore* content = nullptr;
            PersonalScripts::ForeignTarget binding;
            std::vector<PersonalScripts::Instance::ForeignState>* staged = nullptr;

            void validate(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const
            {
                require(execution == expected && ptr.hasLiveReference() && ptr == targetPtr);
            }
            const PersonalScripts::Instance::ForeignState* findStaged() const
            {
                if (!staged) return nullptr;
                const auto it = std::ranges::find(*staged, binding.reference, &PersonalScripts::Instance::ForeignState::reference);
                return it == staged->end() ? nullptr : &*it;
            }
            PersonalScripts::Instance::ForeignState& ensureStaged()
            {
                require(staged != nullptr);
                auto it = std::ranges::find(*staged, binding.reference, &PersonalScripts::Instance::ForeignState::reference);
                if (it != staged->end()) return *it;
                require(staged->size() < PersonalScripts::MaximumForeignTargetsPerStory);
                PersonalScripts::Instance::ForeignState fresh;
                fresh.reference = binding.reference;
                fresh.record = binding.record;
                fresh.isContainer = binding.isContainer;
                fresh.disabled = false;
                for (const auto& entry : binding.initialItems)
                {
                    if (entry.count <= 0) continue;
                    require(fresh.items.size() < PersonalScripts::MaximumTrackedItemsPerStory);
                    fresh.items.push_back(entry);
                }
                staged->push_back(std::move(fresh));
                return staged->back();
            }
            bool isDisabled() const
            {
                if (const auto* s = findStaged()) return s->disabled;
                return false;
            }
            void disable(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
            {
                validate(execution, ptr);
                auto& s = ensureStaged();
                s.disabled = true;
                targetPtr.getRefData().disable();
            }
            void enable(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
            {
                validate(execution, ptr);
                auto& s = ensureStaged();
                s.disabled = false;
                targetPtr.getRefData().enable();
            }
            bool disabled(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
            {
                validate(execution, ptr);
                return isDisabled();
            }
            int itemCount(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                const ESM::RefId& item) const override
            {
                validate(execution, ptr);
                require(content != nullptr);
                validateInventoryItem(*content, item);
                if (const auto* s = findStaged())
                {
                    const auto it = std::ranges::find(s->items, item, &PersonalScripts::ItemBalance::item);
                    return it == s->items.end() ? 0 : it->count;
                }
                const auto it = std::ranges::find(binding.initialItems, item, &PersonalScripts::ItemBalance::item);
                return it == binding.initialItems.end() ? 0 : it->count;
            }
            void addItem(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                const ESM::RefId& item, int count) override
            {
                validate(execution, ptr);
                require(content != nullptr && count > 0 && count <= PersonalScripts::MaximumItemTransferCount);
                validateInventoryItem(*content, item);
                auto& s = ensureStaged();
                auto it = std::ranges::find(s.items, item, &PersonalScripts::ItemBalance::item);
                if (it == s.items.end())
                {
                    require(s.items.size() < PersonalScripts::MaximumTrackedItemsPerStory);
                    s.items.push_back({item, count});
                }
                else
                {
                    require(it->count <= PersonalScripts::MaximumItemTransferCount - count);
                    it->count += count;
                }
            }
            void removeItem(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                const ESM::RefId& item, int count) override
            {
                validate(execution, ptr);
                require(content != nullptr && count > 0 && count <= PersonalScripts::MaximumItemTransferCount);
                validateInventoryItem(*content, item);
                auto& s = ensureStaged();
                auto it = std::ranges::find(s.items, item, &PersonalScripts::ItemBalance::item);
                require(it != s.items.end() && it->count >= count);
                it->count -= count;
            }
            const ESM::Position& position(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
            {
                validate(execution, ptr);
                return targetPtr.getRefData().getPosition();
            }
            void position(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                const std::array<float, 3>& xyz, float yaw, const ESM::RefId& destination) override
            {
                validate(execution, ptr);
                require(!binding.isContainer && content != nullptr
                    && (destination.empty() || cellExists(*content, destination.getRefIdString())));
                std::array<float, 3> orig{binding.position.pos[0], binding.position.pos[1], binding.position.pos[2]};
                PersonalScripts::Instance::Relocation pose{orig, xyz, yaw};
                pose.validate(true);
                auto& s = ensureStaged();
                s.relocation = pose;
                s.activity.reset();
                auto p = targetPtr.getRefData().getPosition();
                std::copy(xyz.begin(), xyz.end(), p.pos);
                p.rot[2] = yaw;
                targetPtr.getRefData().setPosition(p);
            }
            float distance(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& from,
                const ESM::RefId& toId) const override
            {
                validate(execution, from);
                require(resolver != nullptr);
                const auto to = resolver->resolve(execution, toId, false);
                require(!to.isEmpty() && to.hasLiveReference());
                const auto& a = from.getRefData().getPosition().pos;
                const auto& b = to.getRefData().getPosition().pos;
                const double dx = double(a[0]) - b[0], dy = double(a[1]) - b[1], dz = double(a[2]) - b[2];
                const float dist = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
                require(std::isfinite(dist));
                return dist;
            }
            void aiTravel(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                const std::array<float, 3>& destination, bool repeat, const ESM::RefId& actor, float duration) override
            {
                aiPackage(execution, ptr, actor.empty() ? 1 : 2, destination, repeat, actor, duration, {});
            }
            void aiPackage(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, int packageType,
                const std::array<float, 3>& destination, bool repeat, const ESM::RefId& follower, float duration,
                std::string_view cellName, std::span<const unsigned char> idle = {}) override
            {
                validate(execution, ptr);
                require(!binding.isContainer && content != nullptr
                    && packageType >= 0 && packageType <= 3 && std::isfinite(duration) && duration >= 0 && duration <= 720);
                ESM::RefId destCell;
                if (!cellName.empty())
                {
                    require((packageType == 2 || packageType == 3) && cellExists(*content, cellName));
                    destCell = ESM::RefId::stringRefId(cellName);
                }
                const auto& p = targetPtr.getRefData().getPosition();
                const std::array<float, 3> curPos{p.pos[0], p.pos[1], p.pos[2]};
                if (packageType == 0)
                    require(follower.empty() && idle.size() <= 8
                        && std::ranges::all_of(destination, [](float v) { return std::isfinite(v) && v == std::trunc(v) && v >= 0; })
                        && destination[0] <= INT16_MAX && destination[1] <= 720 && destination[2] <= 23);
                else if (!idle.empty()) require(false);
                else if (packageType == 1) require(duration == 0 && follower.empty());
                else require(follower == ESM::RefId::stringRefId("player"));
                const std::array<float, 3> targetPos = packageType == 0 ? curPos : destination;
                std::array<float, 3> orig{binding.position.pos[0], binding.position.pos[1], binding.position.pos[2]};
                PersonalScripts::Instance::Relocation check{orig, targetPos, 0};
                check.validate(true);
                PersonalScripts::Instance::Activity next;
                if (const auto* existing = findStaged(); existing && existing->activity)
                {
                    next.walkSpeed = existing->activity->walkSpeed;
                    next.tick = existing->activity->tick;
                    next.actorImage = existing->activity->actorImage;
                }
                next.escort = (packageType == 2 || packageType == 3);
                next.completed = false;
                next.destination = targetPos;
                next.destinationTimer = 2;
                next.followDistance = 450;
                next.steps = 0;
                next.packageType = (packageType == 0 || packageType == 3 || !destCell.empty()) ? packageType : -1;
                next.destinationCell = std::move(destCell);
                if (packageType == 0)
                {
                    next.wander = ESM::AIWander{int16_t(destination[0]), int16_t(destination[1]),
                        uint8_t(destination[2]), {}, uint8_t(repeat)};
                    std::copy(idle.begin(), idle.end(), next.wander->mIdle);
                }
                next.validate();
                auto& stagedForeign = ensureStaged();
                if (!stagedForeign.relocation)
                    stagedForeign.relocation = PersonalScripts::Instance::Relocation{orig, curPos, p.rot[2]};
                stagedForeign.activity = std::move(next);
            }
            void setForceSneak(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, bool sneak) override
            {
                validate(execution, ptr);
                require(!binding.isContainer);
                ensureStaged().forceSneak = sneak;
            }
            bool forceSneak(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
            {
                validate(execution, ptr);
                require(!binding.isContainer);
                const auto* s = findStaged();
                return s && s->forceSneak;
            }
            bool aiPackageDone(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
            {
                validate(execution, ptr);
                require(!binding.isContainer);
                const auto* s = findStaged();
                return s && s->activity && s->activity->completed;
            }
            int currentAiPackage(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
            {
                validate(execution, ptr);
                require(!binding.isContainer);
                const auto* s = findStaged();
                return s && s->activity ? s->activity->effectivePackageType() : -1;
            }
            bool onDeath(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
            {
                validate(execution, ptr);
                require(!binding.isContainer);
                return !binding.living;
            }
            float health(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, bool ratio) const override
            {
                validate(execution, ptr);
                require(!binding.isContainer);
                return binding.living ? (ratio ? 1.f : 100.f) : 0.f;
            }
        };

        void validateInventoryItem(const MWWorld::ESMStore& content, const ESM::RefId& item)
        {
            require(item.is<ESM::StringRefId>() && !item.empty()
                && item.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                && item.getRefIdString().find('\0') == std::string_view::npos);
            const auto record = MWWorld::inventoryItemRecord(content, item);
            require(record.mScript.empty() || content.get<ESM::Script>().search(record.mScript) != nullptr);
            MWWorld::visitInventoryRecord(content, item, [](const auto& base) {
                require(std::isfinite(base.mData.mWeight) && base.mData.mWeight >= 0.f && base.mData.mValue >= 0);
            });
        }
        void seedPlayerItems(const MWWorld::ESMStore& content, std::vector<PersonalScripts::ItemBalance>& target,
            std::span<const PersonalScripts::ItemBalance> input)
        {
            require(input.size() <= PersonalScripts::MaximumTrackedItemsPerStory);
            std::vector<PersonalScripts::ItemBalance> seeded;
            seeded.reserve(input.size());
            for (size_t i = 0; i < input.size(); ++i)
            {
                const auto& entry = input[i];
                require(entry.count > 0 && entry.count <= PersonalScripts::MaximumItemTransferCount
                    && std::ranges::none_of(
                        std::span(input).first(i), [&](const auto& prev) { return prev.item == entry.item; }));
                validateInventoryItem(content, entry.item);
                seeded.push_back(entry);
            }
            target = std::move(seeded);
        }
        struct StoryItemTransaction
        {
            const MWWorld::ESMStore* content = nullptr;
            const MWScript::ReferenceResolver* resolver = nullptr;
            ESM::RefId sourceRecord;
            uint64_t character = 0, story = 0, sourceReference = 0, sourceKind = 0;
            MWWorld::Ptr sourceActor;
            std::vector<PersonalScripts::ItemBalance>* playerItems = nullptr;
            std::vector<PersonalScripts::ItemBalance>* npcItems = nullptr;
            std::vector<PersonalScripts::ItemReceipt>* receipts = nullptr;
            std::vector<PersonalScripts::Prepared::StagedItemTransfer>* transfers = nullptr;
            bool isPlayer(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const
            {
                require(content && resolver && playerItems && npcItems && receipts && transfers
                    && !ptr.isEmpty() && ptr.hasLiveReference());
                if (!sourceActor.isEmpty() && ptr == sourceActor)
                    return false;
                const auto player = resolver->resolve(execution, ESM::RefId::stringRefId("player"), false);
                require(!player.isEmpty() && player.hasLiveReference() && ptr == player);
                return true;
            }
            int baseNpcCount(const ESM::RefId& item) const
            {
                const auto* npc = content->get<ESM::NPC>().search(sourceRecord);
                require(npc != nullptr);
                int64_t total = 0;
                for (const auto& entry : npc->mInventory.mList)
                    if (entry.mItem == item)
                    {
                        require(entry.mCount > 0 && entry.mCount <= PersonalScripts::MaximumItemTransferCount);
                        total += entry.mCount;
                        require(total <= PersonalScripts::MaximumItemTransferCount);
                    }
                return int(total);
            }
            int itemCount(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, const ESM::RefId& item) const
            {
                validateInventoryItem(*content, item);
                if (isPlayer(execution, ptr))
                {
                    const auto found = std::ranges::find(*playerItems, item, &PersonalScripts::ItemBalance::item);
                    return found == playerItems->end() ? 0 : found->count;
                }
                const auto found = std::ranges::find(*npcItems, item, &PersonalScripts::ItemBalance::item);
                return found == npcItems->end() ? baseNpcCount(item) : found->count;
            }
            void addItem(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, const ESM::RefId& item, int count)
            {
                validateInventoryItem(*content, item);
                require(count > 0 && count <= PersonalScripts::MaximumItemTransferCount
                    && receipts->size() < PersonalScripts::MaximumItemReceiptsPerStory);
                const bool playerTarget = isPlayer(execution, ptr);
                int64_t priorGrantNet = 0;
                bool priorStepGrant = false;
                for (const auto& r : *receipts)
                    if (r.sourceKind == sourceKind && r.sourceId == sourceReference && r.playerTarget == playerTarget
                        && r.item == item)
                    {
                        if (r.step < execution.invocation && r.addition) priorStepGrant = true;
                        priorGrantNet += r.addition ? r.count : -r.count;
                    }
                require(!priorStepGrant || priorGrantNet <= 0);
                auto& balances = playerTarget ? *playerItems : *npcItems;
                auto found = std::ranges::find(balances, item, &PersonalScripts::ItemBalance::item);
                if (found == balances.end())
                {
                    require(balances.size() < PersonalScripts::MaximumTrackedItemsPerStory);
                    balances.push_back({item, playerTarget ? 0 : baseNpcCount(item)});
                    found = std::prev(balances.end());
                }
                require(found->count <= PersonalScripts::MaximumItemTransferCount - count);
                found->count += count;
                const PersonalScripts::ItemReceipt receipt{execution.physicalScope, sourceKind, sourceReference,
                    execution.invocation, playerTarget, true, item, count};
                receipts->push_back(receipt);
                transfers->push_back({character, story, receipt});
            }
            void removeItem(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, const ESM::RefId& item, int count)
            {
                validateInventoryItem(*content, item);
                require(count > 0 && count <= PersonalScripts::MaximumItemTransferCount);
                const bool playerTarget = isPlayer(execution, ptr);
                auto& balances = playerTarget ? *playerItems : *npcItems;
                auto found = std::ranges::find(balances, item, &PersonalScripts::ItemBalance::item);
                const int available = found == balances.end() ? (playerTarget ? 0 : baseNpcCount(item)) : found->count;
                // Keep player payments exact. Stock removal from the source
                // inventory consumes up to the available count.
                const int removed = playerTarget ? count : std::min(count, available);
                if (!removed) return;
                require(available >= removed && receipts->size() < PersonalScripts::MaximumItemReceiptsPerStory);
                if (found == balances.end())
                {
                    require(balances.size() < PersonalScripts::MaximumTrackedItemsPerStory);
                    balances.push_back({item, available});
                    found = std::prev(balances.end());
                }
                found->count -= removed;
                if (playerTarget && found->count == 0)
                    balances.erase(found);
                const PersonalScripts::ItemReceipt receipt{execution.physicalScope, sourceKind, sourceReference,
                    execution.invocation, playerTarget, false, item, removed};
                receipts->push_back(receipt);
                transfers->push_back({character, story, receipt});
            }
        };
    }

    PersonalScripts::PersonalScripts(uint64_t campaign, std::vector<Definition> definitions, CredentialCrypto& crypto)
        : mCampaign(campaign)
        , mDefinitions(std::move(definitions))
    {
        require(campaign && !mDefinitions.empty() && mDefinitions.size() <= MaximumInstances);
        size_t scripts = 0;
        mDialogues = std::ranges::any_of(mDefinitions, [](const auto& entry) { return !entry.dialogues.empty(); });
        mStockDialogue = std::ranges::any_of(mDefinitions, [](const auto& entry) { return entry.stockDialogue; });
        mEncounters = std::ranges::any_of(mDefinitions, [](const auto& entry) { return bool(entry.encounter); });
        mResults.resize(mDefinitions.size());
        mRestorations.resize(mDefinitions.size());
        for (size_t i = 0; i < mDefinitions.size(); ++i)
        {
            const auto& entry = mDefinitions[i];
            require(entry.stockDialogue == (entry.story == StockDialogueStory));
            const bool stockDialogue = entry.stockDialogue;
            require(!stockDialogue || !entry.encounter);
            require(entry.character && entry.story && entry.script);
            require(!stockDialogue || (!entry.running && entry.members.empty()
                && entry.script->initial().runtime.globals.empty()));
            if (entry.containerActivation)
                require(!stockDialogue && entry.encounter && entry.running && entry.members.empty());
            require(entry.activations.size() <= MaximumScriptsPerBank);
            for (const auto& act : entry.activations)
                require(act.reference != 0 && act.record.is<ESM::StringRefId>() && !act.record.empty()
                    && act.record.getRefIdString().size() <= 128 && act.scriptIndex <= entry.members.size());
            require(entry.script->sourceRecord().empty()
                || (entry.encounter && entry.script->sourceRecord() == entry.encounter->record));
            if (entry.encounter)
            {
                require(entry.encounter->reference
                    && entry.encounter->record.is<ESM::StringRefId>() && !entry.encounter->record.empty()
                    && !entry.encounter->cell.empty()
                    && (entry.encounter->cell.is<ESM::ESM3ExteriorCellRefId>()
                        || (entry.encounter->cell.is<ESM::StringRefId>() && entry.encounter->cell.getRefIdString().size() <= 128))
                    && entry.encounter->record.getRefIdString().size() <= 128);
                if (!entry.containerActivation && !entry.activatorSource)
                    mRestorations[i] = entry.script->compileResult("Enable", true, entry.encounter->record, true);
            }
            require(entry.members.size() < MaximumScriptsPerBank
                && (entry.script->bankCapable() || (entry.members.empty() && entry.running)));
            scripts += 1 + entry.members.size(); require(scripts <= MaximumBankScripts);
            std::vector<ESM::RefId> names{entry.script->initial().runtime.script.mId};
            for (size_t mIdx = 0; mIdx < entry.members.size(); ++mIdx)
            {
                const auto& member = entry.members[mIdx];
                require(member.script && member.script->bankCapable());
                const auto actIt = std::ranges::find(entry.activations, mIdx + 1, &Definition::ScriptedActivation::scriptIndex);
                const ESM::RefId expectedSource = actIt != entry.activations.end() ? actIt->record : entry.script->sourceRecord();
                require(member.script->sourceRecord() == expectedSource);
                const auto id = member.script->initial().runtime.script.mId;
                require(std::ranges::find(names, id) == names.end()); names.push_back(id);
            }
            for (size_t j = 0; j < i; ++j)
            {
                require(entry.character != mDefinitions[j].character || entry.story != mDefinitions[j].story);
                require(!mEncounters || entry.story != mDefinitions[j].story || entry.encounter == mDefinitions[j].encounter);
            }
            require(!mDialogues || (!entry.dialogues.empty() && entry.dialogues.size() <= (stockDialogue
                ? MWScript::DialogueState::MaximumCatalogueRecords : MWScript::DialogueState::MaximumRecords)));
            size_t infos = 0, catalogueBytes = 0;
            for (size_t d = 0; d < entry.dialogues.size(); ++d)
            {
                const auto& dialogue = entry.dialogues[d];
                require(dialogue.mId.is<ESM::StringRefId>() && !dialogue.mId.empty()
                    && dialogue.mId.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                    && dialogue.mId.getRefIdString().find('\0') == std::string_view::npos
                    && (dialogue.mType == ESM::Dialogue::Topic || dialogue.mType == ESM::Dialogue::Journal
                        || (stockDialogue && dialogue.mType == ESM::Dialogue::Greeting)));
                for (size_t j = 0; j < d; ++j) require(entry.dialogues[j].mId != dialogue.mId);
                infos += dialogue.mInfo.size();
                require(stockDialogue ? (infos <= 131072 && dialogue.mInfo.size() <= MWScript::DialogueState::MaximumCatalogueInfos)
                    : infos <= MWScript::DialogueState::MaximumInfos);
                std::unordered_set<ESM::RefId> identities;
                identities.reserve(dialogue.mInfo.size());
                for (const auto& info : dialogue.mInfo)
                {
                    catalogueBytes += info.mResponse.size() + info.mResultScript.size();
                    require(!stockDialogue || catalogueBytes <= 64 * 1024 * 1024);
                    require(!info.mId.empty() && info.mId.is<ESM::StringRefId>()
                        && info.mId.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                        && info.mId.getRefIdString().find('\0') == std::string_view::npos
                        && info.mQuestStatus >= ESM::DialInfo::QS_None && info.mQuestStatus <= ESM::DialInfo::QS_Restart
                        && (dialogue.mType != ESM::Dialogue::Topic
                            || (info.mData.mDisposition >= 0 && info.mData.mDisposition <= 100))
                        && info.mResponse.size() <= 4096
                        && info.mResponse.find('\0') == std::string::npos
                        && info.mResultScript.size() <= MWScript::WorldScript::MaximumSourceBytes
                        && info.mSelects.size() <= 16 && identities.insert(info.mId).second);
                    for (const auto& name : {info.mActor, info.mRace, info.mClass, info.mFaction, info.mPcFaction, info.mCell})
                        require(name.empty() || (name.is<ESM::StringRefId>()
                            && name.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                            && name.getRefIdString().find('\0') == std::string_view::npos));
                    for (const auto& select : info.mSelects)
                    {
                        require(select.mVariable.size() <= MWScript::WorldScript::MaximumNameBytes
                            && select.mVariable.find('\0') == std::string::npos);
                        if (const auto* value = std::get_if<float>(&select.mValue)) require(std::isfinite(*value));
                    }
                    if (!stockDialogue && dialogue.mType == ESM::Dialogue::Topic)
                    {
                        // Both owner and bound guest NPCs can execute scoped dialogue results;
                        // relocation stays restricted to the encounter owner.
                        const bool ownerInfo = entry.encounter && !entry.containerActivation && !entry.activatorSource
                            && info.mActor == entry.encounter->record;
                        const bool physical = bool(entry.encounter);
                        const ESM::RefId ref = ownerInfo ? entry.encounter->record
                            : (!info.mActor.empty() ? info.mActor
                                : (entry.encounter ? entry.encounter->record : ESM::RefId{}));
                        mResults[i].push_back({dialogue.mId, info.mId, entry.script->compileResult(info.mResultScript,
                            physical, physical ? ref : ESM::RefId{},
                            false, ownerInfo, physical)});
                    }
                }
            }
        }
        require(!mDialogues || scripts <= MaximumBankScripts);
        // Includes every script's content/source/defaults/limits digest and the
        // complete ordered ownership policy. No session identities or pointers.
        auto binding = encode(initial());
        constexpr std::string_view canonicalLimits = "canonical-personal-runtime-1;banks;dialogue;intents;encounters;returns;enables;relocations;source-waits;life-events;fair-opportunities;activities;npc-banks;parties";
        binding.insert(binding.end(), canonicalLimits.begin(), canonicalLimits.end());
        for (const auto& entry : mDefinitions) if (entry.encounter)
        {
            word(binding, entry.encounter->reference);
            ref(binding, entry.encounter->record);
            if (entry.encounter->cell.is<ESM::StringRefId>())
                ref(binding, entry.encounter->cell);
            else
            {
                const auto text = entry.encounter->cell.serializeText();
                word(binding, text.size());
                binding.insert(binding.end(), text.begin(), text.end());
            }
        }
        if (mDialogues)
        {
            if (mStockDialogue)
            {
                constexpr std::string_view limits = "stock-town-dialogue-3;8192;131072;4096;67108864;selected-result;64-known-topics;stock-greetings;staged-player-stats;canonical-clothing;read-only-scripted-npcs;read-only-globals-1024;crime-globals;canonical-calendar;no-quest-writes";
                binding.insert(binding.end(), limits.begin(), limits.end());
            }
            std::ostringstream output(std::ios::binary); ESM::ESMWriter writer;
            writer.setVersion(ESM::VER_130); writer.setFormatVersion(ESM::CurrentSaveGameFormatVersion); writer.save(output);
            for (const auto& entry : mDefinitions)
                for (const auto& dialogue : entry.dialogues)
                {
                    writer.startRecord("DIAL"); dialogue.save(writer); writer.endRecord("DIAL");
                    for (const auto& info : dialogue.mInfo)
                    { writer.startRecord("INFO"); info.save(writer); writer.endRecord("INFO"); }
                }
            writer.close(); const auto policy = output.str(); binding.insert(binding.end(), policy.begin(), policy.end());
        }
        require(crypto.sha256(std::as_bytes(std::span(binding)), mIdentity));
    }

    PersonalScripts::State PersonalScripts::initial() const
    {
        State state;
        for (const auto& entry : mDefinitions)
        {
            state.push_back({{MWScript::ExecutionContext::Ownership::Character, mCampaign, entry.story, 1,
                entry.character, 0, 0, 0, 0}, 0, entry.script->initial()});
            auto& instance = state.back(); instance.runtime.runtime.script.mRunning = entry.running;
            if (!entry.stockDialogue)
            {
                if (!entry.initialTopics.empty())
                {
                    for (const auto& topicId : entry.initialTopics)
                        if (instance.dialogue.topics.size() < MWScript::DialogueState::MaximumRecords
                            && std::ranges::find(instance.dialogue.topics, topicId) == instance.dialogue.topics.end())
                            instance.dialogue.topics.push_back(topicId);
                }
                else
                {
                    for (const auto& dialogue : entry.dialogues)
                        if (dialogue.mType == ESM::Dialogue::Topic)
                        {
                            instance.dialogue.topics.push_back(dialogue.mId);
                            break;
                        }
                }
            }
            for (const auto& member : entry.members)
            {
                auto value = member.script->initial(); value.runtime.script.mRunning = member.running;
                value.runtime.globals.clear(); instance.members.push_back(std::move(value));
            }
        }
        return state;
    }

    ReliablePersonalDialogue PersonalScripts::view(const Instance& state, SessionId target,
        SessionGeneration generation, ServerTick tick, CanonicalRevision revision)
    {
        ReliablePersonalDialogue value{target, generation, tick, revision};
        value.story = state.last.story; value.revision = state.dialogueRevision;
        value.command = state.dialogueCommand; value.speaker = state.dialogueRequest.speaker;
        value.life = state.dialogueRequest.life; value.topic = state.dialogueRequest.topic;
        for (const auto& c : state.choices) value.choices.push_back({c.text, c.id});
        for (const auto& q : state.dialogue.quests)
            value.quests.push_back({q.mTopic.toString(), q.mState, bool(q.mFinished)});
        for (const auto& e : state.dialogue.entries)
            value.entries.push_back({e.topic.toString(), e.info.toString(), e.text,
                e.stamp.day, e.stamp.month, e.stamp.dayOfMonth});
        for (const auto& t : state.dialogue.topics) value.topics.push_back(t.toString());
        const bool hasPartyStatus = state.party.partyId || state.party.partyRevision || state.party.separated;
        if (state.sourceWait || state.reservedLife || hasPartyStatus)
        {
            const auto& context = state.sourceWait ? state.sourceWait->invocation : state.last;
            const uint64_t ref = context.sourceReference ? context.sourceReference : state.party.encounterReference;
            const uint64_t life = context.sourceLife ? context.sourceLife : state.party.encounterLife;
            if (ref && life)
            {
                const uint64_t activeScope = (state.encounterLife && !state.encounterReturned)
                    ? state.last.physicalScope
                    : (state.party.partyId && !state.party.suspended && state.party.sharedScope > 1
                              ? state.party.sharedScope
                              : 1);
                value.encounter = DialogueEncounterStatus{ref, life,
                    state.sourceWait ? state.sourceWait->sinceTick : 0,
                    state.sourceWait ? state.sourceWait->respawnTick : 0, state.reservedLife, {},
                    state.party.partyId, state.party.partyRevision, state.party.controller,
                    state.party.controllerRevision, hasPartyStatus ? activeScope : 1, state.party.helper,
                    hasPartyStatus && (state.party.separated || state.party.suspended || activeScope > 1)};
            }
        }
        return value;
    }

    void PersonalScripts::validate(const Instance& state, size_t index) const
    {
        const auto& expected = mDefinitions.at(index);
        const auto& last = state.last;
        if (expected.containerActivation)
        {
            const bool hasTopics = std::ranges::any_of(expected.dialogues, [](const auto& d) {
                return d.mType == ESM::Dialogue::Topic;
            });
            require(!state.encounterLife && !state.sourceWait && !state.deathCursor && !state.reservedLife && !state.clockTicks
                && !state.scheduledTick
                && (hasTopics || (!state.dialogueCommand && !last.causalEvent
                    && (!last.sourceReference || (last.sourceReference == expected.encounter->reference && last.sourceLife == 1)))));
        }
        const bool stockDialogue = expected.stockDialogue;
        const bool hasSource = expected.encounter && !stockDialogue;
        const bool hasActorSource = hasSource && !expected.containerActivation;
        require(!stockDialogue || (!state.runtime.runtime.script.mRunning && !state.encounterLife
            && !state.sourceWait && !state.reservedLife && !state.clockTicks
            && state.playerItems.empty() && state.npcItems.empty() && state.itemReceipts.empty()));
        const bool guest = hasSource && last.sourceReference && last.sourceReference != expected.encounter->reference;
        if (guest)
        {
            require((mStockDialogue || expected.containerActivation || expected.activatorSource) && last.causalEvent);
            const auto topic = std::ranges::find(expected.dialogues, state.lastTopic, &ESM::Dialogue::mId);
            require(topic != expected.dialogues.end() && topic->mType == ESM::Dialogue::Topic
                && std::ranges::any_of(topic->mInfo, [&](const auto& info) {
                    return info.mId == state.lastInfo && (info.mActor.empty() || info.mActor != expected.encounter->record);
                }));
        }
        require(!hasSource || !last.sourceReference || last.sourceLife);
        require(hasActorSource ? state.clockTicks <= state.scheduledTick : !state.clockTicks && !state.sourceWait);
        require(hasActorSource ? state.deathCursor <= MaximumLifeEvents && (guest || state.deathCursor <= last.sourceLife)
            : !state.deathCursor);
        require(bool(state.reservedLife) == bool(state.reservationTick)
            && (!state.reservedLife || (hasActorSource && !state.encounterLife && state.reservedLife > state.deathCursor
                && state.reservedLife <= MaximumLifeEvents && state.reservationTick <= state.scheduledTick)));
        if (state.sourceWait)
        {
            const auto& wait = *state.sourceWait;
            auto expectedInvocation = last;
            require(last.invocation != UINT64_MAX);
            ++expectedInvocation.invocation; expectedInvocation.causalEvent = 0;
            expectedInvocation.sourceReference = expected.encounter->reference;
            expectedInvocation.sourceLife = wait.invocation.sourceLife;
            require(hasActorSource && !state.encounterLife && wait.invocation == expectedInvocation
                && wait.invocation.sourceLife && wait.reason == 1 && wait.sinceTick
                && wait.sinceTick <= state.scheduledTick && wait.instruction >= 0
                && wait.instruction < MWScript::WorldScript::MaximumInstructions
                && wait.respawnTick
                && ((wait.script == state.runtime.runtime.script.mId && state.runtime.runtime.script.mRunning)
                    || std::ranges::any_of(state.members, [&](const auto& member) {
                        return wait.script == member.runtime.script.mId && member.runtime.script.mRunning;
                    })));
        }
        require(!state.encounterLife || (expected.encounter && last.sourceReference == expected.encounter->reference
            && last.sourceLife == state.encounterLife && state.choices.empty()));
        require(!state.encounterReturned || state.encounterLife);
        require(!state.encounterEnabled || (state.encounterLife && state.encounterReturned && !state.relocation));
        require(state.encounterEnabled == (state.encounterReturned && !state.relocation));
        require(!state.relocation || (state.encounterLife && !state.encounterEnabled));
        if (state.relocation) state.relocation->validate(true);
        require(!state.activity || (state.relocation && state.encounterLife
            && (!state.encounterReturned || state.activity->completed || state.activity->effectivePackageType() == 0)));
        if (state.activity)
        {
            state.activity->validate();
            Instance::Relocation target{state.relocation->origin, state.activity->destination, 0}; target.validate(true);
        }
        if (state.encounterLife)
            require(std::ranges::any_of(state.npcs, [&](const auto& npc) {
                return npc.reference == expected.encounter->reference && npc.life == state.encounterLife
                    && npc.record == expected.encounter->record;
            }));
        const uint64_t expectedPhysicalScope = state.encounterLife
            ? (state.party.sharedScope && !state.encounterReturned ? state.party.sharedScope : index + 2)
            : 1;
        require(last.ownership == MWScript::ExecutionContext::Ownership::Character && last.campaign == mCampaign
            && last.character == expected.character && last.story == expected.story && last.physicalScope == expectedPhysicalScope
            && (mDialogues || hasSource || (!last.sourceReference && !last.sourceLife))
            && (expected.script->bankCapable() ? last.invocation >= state.runtime.tick : last.invocation == state.runtime.tick)
            && last.causalEvent <= state.eventCursor
            && (!last.causalEvent || last.causalEvent == state.eventCursor)
            && (last.invocation || (!last.causalEvent && !state.eventCursor && (!state.scheduledTick || state.sourceWait))));
        require(bool(state.dialogueRevision) == bool(state.dialogueCommand) && state.choices.size() <= 8
            && state.talkedSpeakers.size() <= 64);
        if (state.dialogueRevision)
        {
            const auto& request = state.dialogueRequest;
            require(validDialogueIntent(request) && request.story == expected.story
                && request.revision + 1 == state.dialogueRevision);
            auto execution = last;
            if (!execution.invocation)
                execution.invocation = 1;
            auto copy = state.dialogue;
            MWScript::DialogueState dialogue(execution, copy, expected.dialogues, true, stockDialogue);
            if (!stockDialogue || request.topic != StockDialogueGreeting)
                (void)dialogue.record(ESM::RefId::stringRefId(request.topic), ESM::Dialogue::Topic);
            require(std::ranges::find(state.talkedSpeakers, request.speaker) != state.talkedSpeakers.end());
        }
        else
            require(
                state.dialogueRequest == DialogueIntent{} && state.choices.empty() && state.talkedSpeakers.empty());
        for (size_t i = 0; i < state.choices.size(); ++i)
        {
            const auto& choice = state.choices[i];
            require(choice.id >= 0 && !choice.text.empty() && choice.text.size() <= 256
                && choice.text.find('\0') == choice.text.npos
                && std::ranges::none_of(
                    std::span(state.choices).first(i), [&](const auto& c) { return c.id == choice.id; }));
        }
        for (size_t i = 0; i < state.talkedSpeakers.size(); ++i)
            require(state.talkedSpeakers[i]
                && std::find(
                       state.talkedSpeakers.begin(), state.talkedSpeakers.begin() + i, state.talkedSpeakers[i])
                    == state.talkedSpeakers.begin() + i);
        require(state.npcs.size() <= MaximumNpcsPerStory);
        for (size_t i = 0; i < state.npcs.size(); ++i)
        {
            const auto& npc = state.npcs[i];
            require(bool(npc.reference) == bool(npc.life) && npc.record.is<ESM::StringRefId>() && !npc.record.empty()
                && npc.record.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                && npc.record.getRefIdString().find('\0') == std::string_view::npos
                && (!npc.reference || (state.encounterLife && npc.reference == expected.encounter->reference)
                    || std::ranges::find(state.talkedSpeakers, npc.reference) != state.talkedSpeakers.end())
                && std::ranges::none_of(std::span(state.npcs).first(i), [&](const auto& previous) {
                    return (npc.reference && previous.reference == npc.reference)
                        || ((!npc.reference || !previous.reference) && previous.record == npc.record);
                }));
        }
        require(state.members.size() == expected.members.size());
        for (const auto& member : state.members)
            require(member.tick <= last.invocation && member.runtime.globals.empty());
        if (last.invocation) last.validate();
        if (mDialogues)
        {
            auto execution = last; if (!execution.invocation) execution.invocation = 1;
            auto progress = state.dialogue;
            MWScript::DialogueState dialogue(execution, progress, expected.dialogues, true, stockDialogue);
            require((hasSource || state.lastTopic.empty() == !last.sourceReference)
                && state.lastTopic.empty() == state.lastInfo.empty());
            if (!state.lastTopic.empty())
            {
                const auto found = std::ranges::find(expected.dialogues, state.lastTopic, &ESM::Dialogue::mId);
                require(found != expected.dialogues.end());
                const auto& topic = dialogue.record(state.lastTopic,
                    stockDialogue && found->mType == ESM::Dialogue::Greeting ? ESM::Dialogue::Greeting : ESM::Dialogue::Topic);
                require(last.causalEvent && state.lastChoice >= -1
                    && std::ranges::any_of(topic.mInfo, [&](const auto& info) { return info.mId == state.lastInfo; }));
            }
            else require(state.lastChoice == -1);
        }
        else require(state.dialogue.quests.empty() && state.dialogue.entries.empty() && state.dialogue.topics.empty()
            && state.lastTopic.empty() && state.lastInfo.empty() && state.lastChoice == -1);
        require(!encodeReliablePersonalDialogue(view(state, *SessionId::fromValue(1), SessionGeneration::initial(),
            ServerTick::initial(), CanonicalRevision::initial())).empty());
        const auto validateBalances = [&](const std::vector<ItemBalance>& balances, bool nonZero) {
            require(balances.size() <= MaximumTrackedItemsPerStory);
            for (size_t i = 0; i < balances.size(); ++i)
            {
                const auto& entry = balances[i];
                require(entry.item.is<ESM::StringRefId>() && !entry.item.empty()
                    && entry.item.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                    && entry.item.getRefIdString().find('\0') == std::string_view::npos
                    && entry.count >= (nonZero ? 1 : 0) && entry.count <= MaximumItemTransferCount
                    && std::ranges::none_of(
                        std::span(balances).first(i), [&](const auto& prev) { return prev.item == entry.item; }));
            }
        };
        validateBalances(state.playerItems, true);
        validateBalances(state.npcItems, false);
        require(state.itemReceipts.size() <= MaximumItemReceiptsPerStory);
        uint64_t previousStep = 0;
        for (size_t i = 0; i < state.itemReceipts.size(); ++i)
        {
            const auto& r = state.itemReceipts[i];
            const bool containerSource = r.sourceKind == 3 || r.sourceKind == 4;
            require((r.scope == 1 || (r.scope >= 2 && r.scope <= mDefinitions.size() + 1))
                && (r.sourceKind == 1 || r.sourceKind == 2
                    || (r.sourceKind == 3 && r.sourceId != 0 && r.playerTarget && r.addition && r.step == 1)
                    || (r.sourceKind == 4 && r.sourceId != 0 && r.playerTarget && r.addition && r.step >= 1))
                && (containerSource || (expected.encounter && (r.sourceId == expected.encounter->reference || (r.sourceKind == 1 && r.sourceId != 0)))) && r.step >= 1
                && (containerSource || (r.step <= last.invocation && r.step >= previousStep)) && r.item.is<ESM::StringRefId>()
                && !r.item.empty() && r.item.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                && r.item.getRefIdString().find('\0') == std::string_view::npos && r.count >= 1
                && r.count <= MaximumItemTransferCount);
            if (r.addition && r.sourceKind != 4)
            {
                int64_t priorNet = 0;
                bool priorGrant = false;
                for (size_t j = 0; j < i; ++j)
                {
                    const auto& prev = state.itemReceipts[j];
                    if (prev.sourceKind == r.sourceKind && prev.sourceId == r.sourceId
                        && prev.playerTarget == r.playerTarget && prev.item == r.item)
                    {
                        if ((r.sourceKind == 3 || prev.step < r.step) && prev.addition) priorGrant = true;
                        priorNet += prev.addition ? prev.count : -prev.count;
                    }
                }
                require(r.sourceKind == 3 ? !priorGrant : (!priorGrant || priorNet <= 0));
            }
            if (!containerSource) previousStep = r.step;
        }
        const auto& p = state.party;
        if (!p.partyId)
            require(!p.controller && !p.helper && !p.suspended && !p.sharedScope);
        else
        {
            require(p.partyRevision > 0 && p.controllerRevision > 0 && !p.separated);
            if (p.controller)
                require(std::ranges::any_of(mDefinitions, [&](const auto& d) {
                    return d.story == expected.story && d.character == p.controller;
                }));
            if (p.sharedScope)
                require(p.sharedScope >= 2 && p.sharedScope <= mDefinitions.size() + 1 && !state.encounterReturned);
        }
        require(bool(p.encounterReference) == bool(p.encounterLife));
        if (p.encounterReference)
            require(expected.encounter && p.encounterReference == expected.encounter->reference
                && p.encounterLife <= MaximumLifeEvents);
        if (p.stepPartyId)
        {
            require(p.stepPartyRevision > 0 && p.stepController && p.stepControllerRevision > 0
                && !p.stepParticipants.empty() && p.stepParticipants.size() <= MaximumPartyMembers);
            for (size_t i = 0; i < p.stepParticipants.size(); ++i)
                require(std::ranges::any_of(mDefinitions, [&](const auto& d) {
                        return d.story == expected.story && d.character == p.stepParticipants[i];
                    })
                    && std::find(p.stepParticipants.begin(), p.stepParticipants.begin() + i, p.stepParticipants[i])
                        == p.stepParticipants.begin() + i);
        }
        else
            require(!p.stepPartyRevision && !p.stepController && !p.stepControllerRevision
                && p.stepParticipants.empty());
        require(p.helperLives.size() <= MaximumLifeEvents);
        for (size_t i = 0; i < p.helperLives.size(); ++i)
            require(p.helperLives[i] >= 1 && p.helperLives[i] <= MaximumLifeEvents
                && (!i || p.helperLives[i] > p.helperLives[i - 1]));
        require(state.rewardReceipts.size() <= MaximumRewardReceiptsPerStory);
        for (size_t i = 0; i < state.rewardReceipts.size(); ++i)
        {
            const auto& r = state.rewardReceipts[i];
            require(r.occurrence >= 1 && r.occurrence <= last.invocation && r.effect >= 1
                && r.recipient == expected.character && (r.sourceKind == 1 || r.sourceKind == 2)
                && expected.encounter && (r.sourceId == expected.encounter->reference || (r.sourceKind == 1 && r.sourceId != 0))
                && !r.topic.empty() && r.topic.is<ESM::StringRefId>()
                && (r.sourceKind == 1 ? (!r.info.empty() && r.info.is<ESM::StringRefId>()) : r.info.empty())
                && !r.item.empty() && r.item.is<ESM::StringRefId>()
                && r.item.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                && r.item.getRefIdString().find('\0') == std::string_view::npos
                && r.count >= 1 && r.count <= MaximumItemTransferCount
                && std::ranges::none_of(std::span(state.rewardReceipts).first(i), [&](const auto& prev) {
                       return prev.sourceKind == r.sourceKind && prev.sourceId == r.sourceId
                           && prev.recipient == r.recipient && prev.effect == r.effect && prev.topic == r.topic
                           && (r.sourceKind == 1 ? prev.info == r.info : prev.item == r.item);
                   }));
        }
        require(state.foreignStates.size() <= MaximumForeignTargetsPerStory);
        for (size_t i = 0; i < state.foreignStates.size(); ++i)
        {
            const auto& f = state.foreignStates[i];
            require(f.reference != 0 && !f.record.empty() && f.record.is<ESM::StringRefId>()
                && f.record.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                && f.record.getRefIdString().find('\0') == std::string_view::npos
                && f.items.size() <= MaximumTrackedItemsPerStory
                && (!f.isContainer || (!f.relocation && !f.activity && !f.forceSneak))
                && std::ranges::none_of(std::span(state.foreignStates).first(i), [&](const auto& prev) {
                       return prev.reference == f.reference;
                   }));
            for (size_t j = 0; j < f.items.size(); ++j)
            {
                const auto& item = f.items[j];
                require(!item.item.empty() && item.item.is<ESM::StringRefId>()
                    && item.item.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                    && item.item.getRefIdString().find('\0') == std::string_view::npos
                    && item.count >= 0 && item.count <= MaximumItemTransferCount
                    && std::ranges::none_of(std::span(f.items).first(j), [&](const auto& prev) {
                           return prev.item == item.item;
                       }));
            }
            if (f.relocation) f.relocation->validate(true);
            if (f.activity) f.activity->validate();
        }
    }

    void PersonalScripts::Instance::Activity::validate() const
    {
        require(std::ranges::all_of(destination, [](float v) { return std::isfinite(v) && std::abs(v) <= 1e6f; })
            && std::isfinite(destinationTimer) && destinationTimer >= -1.f/30 && destinationTimer <= 2
            && std::isfinite(followDistance) && followDistance >= 250 && followDistance <= 4096
            && std::isfinite(walkSpeed) && walkSpeed >= 0 && walkSpeed <= 4096
            && packageType >= -1 && packageType <= 3
            && (bool(wander) == (packageType == 0))
            && (!wander || (wander->mDistance >= 0 && wander->mDuration >= 0 && wander->mDuration <= 720
                && wander->mTimeOfDay <= 23 && wander->mShouldRepeat <= 1))
            && (destinationCell.empty()
                || (destinationCell.is<ESM::StringRefId>()
                    && destinationCell.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                    && destinationCell.getRefIdString().find('\0') == std::string_view::npos
                    && (packageType == 2 || packageType == 3)))
            && actorImage.size() <= 65536 && steps <= tick && (!steps || !actorImage.empty())
            && (!completed || steps));
    }

    std::vector<char> PersonalScripts::encode(const State& state) const
    {
        require(state.size() == mDefinitions.size());
        for (size_t i = 0; i < state.size(); ++i)
        {
            if (state[i].encounterLife && (state[i].relocation || !mStockDialogue))
                require(std::ranges::none_of(std::span(state).first(i), [&](const auto& previous) {
                    return previous.encounterLife && (previous.relocation || !mStockDialogue)
                        && previous.last.character == state[i].last.character;
                }));
            if (state[i].party.partyId)
                for (size_t j = 0; j < i; ++j)
                    if (state[j].last.story == state[i].last.story && state[j].party.partyId == state[i].party.partyId)
                        require(state[j].party.partyRevision == state[i].party.partyRevision
                            && state[j].party.controller == state[i].party.controller
                            && state[j].party.controllerRevision == state[i].party.controllerRevision
                            && state[j].party.sharedScope == state[i].party.sharedScope);
        }
        std::vector<char> bytes;
        word(bytes, CanonicalMagic);
        for (auto value : mIdentity.bytes) bytes.push_back(static_cast<char>(std::to_integer<unsigned char>(value)));
        word(bytes, state.size());
        for (size_t i = 0; i < state.size(); ++i)
        {
            validate(state[i], i);
            const auto image = mDefinitions[i].script->encode(state[i].runtime);
            context(bytes, state[i].last); word(bytes, state[i].eventCursor); word(bytes, image.size());
            word(bytes, state[i].scheduledTick);
            bytes.insert(bytes.end(), image.begin(), image.end());
            word(bytes, state[i].members.size());
            for (size_t j = 0; j < state[i].members.size(); ++j)
            {
                auto member = state[i].members[j]; member.runtime.globals = state[i].runtime.runtime.globals;
                const auto encoded = mDefinitions[i].members[j].script->encode(member);
                word(bytes, encoded.size()); bytes.insert(bytes.end(), encoded.begin(), encoded.end());
            }
            progression(bytes, state[i], true);
            sourceWait(bytes, state[i]);
            word(bytes, state[i].deathCursor);
            word(bytes, state[i].reservedLife); word(bytes, state[i].reservationTick);
            conversation(bytes, state[i]);
            npcs(bytes, state[i]);
            word(bytes, state[i].encounterLife);
            word(bytes, state[i].encounterReturned);
            word(bytes, state[i].encounterEnabled);
            word(bytes, bool(state[i].relocation));
            if (state[i].relocation)
            {
                for (float value : state[i].relocation->origin) word(bytes, std::bit_cast<uint32_t>(value));
                for (float value : state[i].relocation->position) word(bytes, std::bit_cast<uint32_t>(value));
                word(bytes, std::bit_cast<uint32_t>(state[i].relocation->yaw));
            }
            activity(bytes, state[i], true);
            items(bytes, state[i]);
            party(bytes, state[i]);
            foreignStates(bytes, state[i]);
        }
        require(bytes.size() <= MaximumImageBytes);
        return bytes;
    }

    PersonalScripts::State PersonalScripts::restore(std::span<const char> bytes) const
    {
        require(bytes.size() <= MaximumImageBytes);
        Cursor input{bytes};
        require(input.word() == CanonicalMagic);
        const auto identity = input.take(32);
        require(std::equal(identity.begin(), identity.end(), reinterpret_cast<const char*>(mIdentity.bytes.data())));
        const auto count = input.word(); require(count == mDefinitions.size());
        // Complete the outer structural pass before allocating any state.
        Cursor preflight = input;
        for (size_t i = 0; i < count; ++i)
        {
            preflight.take(72);
            const auto size = preflight.word(); require(size && size <= SharedWorldScript::MaximumImageBytes);
            preflight.take(8);
            preflight.take(size);
            require(preflight.word() == mDefinitions[i].members.size());
            for (size_t j = 0; j < mDefinitions[i].members.size(); ++j)
            {
                const auto memberSize = preflight.word();
                require(memberSize && memberSize <= SharedWorldScript::MaximumImageBytes); preflight.take(memberSize);
            }
            progression(preflight, nullptr, true);
            sourceWait(preflight, nullptr);
            require(preflight.word() <= MaximumLifeEvents);
            require(preflight.word() <= MaximumLifeEvents); preflight.take(8);
            conversation(preflight, nullptr);
            npcs(preflight, nullptr);
            preflight.take(8);
            require(preflight.word() <= 1);
            require(preflight.word() <= 1);
            const auto present = preflight.word(); require(present <= 1);
            if (present)
            {
                Instance::Relocation pose;
                const auto real = [&] {
                    const auto bits = preflight.word(); require(bits <= UINT32_MAX);
                    return std::bit_cast<float>(uint32_t(bits));
                };
                for (auto& value : pose.origin) value = real();
                for (auto& value : pose.position) value = real();
                pose.yaw = real(); pose.validate(true);
            }
            activity(preflight, nullptr, true);
            items(preflight, nullptr);
            party(preflight, nullptr);
            foreignStates(preflight, nullptr);
        }
        require(preflight.bytes.empty());
        State state;
        state.reserve(size_t(count));
        for (size_t i = 0; i < count; ++i)
        {
            auto last = context(input); const auto event = input.word(), size = input.word();
            const auto scheduledTick = input.word();
            Instance entry{last, event, mDefinitions[i].script->restore(input.take(size)), scheduledTick};
            require(input.word() == mDefinitions[i].members.size());
            for (const auto& definition : mDefinitions[i].members)
            {
                const auto memberSize = input.word();
                auto member = definition.script->restore(input.take(memberSize));
                member.runtime.globals.clear(); entry.members.push_back(std::move(member));
            }
            progression(input, &entry, true);
            sourceWait(input, &entry);
            entry.deathCursor = input.word();
            entry.reservedLife = input.word(); entry.reservationTick = input.word();
            conversation(input, &entry);
            npcs(input, &entry);
            entry.encounterLife = input.word();
            { const auto returned = input.word(); require(returned <= 1); entry.encounterReturned = returned; }
            { const auto enabled = input.word(); require(enabled <= 1); entry.encounterEnabled = enabled; }
            if (input.word())
            {
                entry.relocation.emplace();
                for (auto& value : entry.relocation->origin) value = std::bit_cast<float>(uint32_t(input.word()));
                for (auto& value : entry.relocation->position) value = std::bit_cast<float>(uint32_t(input.word()));
                entry.relocation->yaw = std::bit_cast<float>(uint32_t(input.word()));
            }
            activity(input, &entry, true);
            items(input, &entry);
            party(input, &entry);
            foreignStates(input, &entry);
            validate(entry, i); state.push_back(std::move(entry));
        }
        require(encode(state) == std::vector<char>(bytes.begin(), bytes.end()));
        return state;
    }

    std::vector<char> PersonalScripts::encodeInstance(const Instance& state, size_t i) const
    {
        require(i < mDefinitions.size());
        validate(state, i);
        std::vector<char> bytes;
        const auto image = mDefinitions[i].script->encode(state.runtime);
        context(bytes, state.last); word(bytes, state.eventCursor); word(bytes, image.size());
        word(bytes, state.scheduledTick);
        bytes.insert(bytes.end(), image.begin(), image.end());
        word(bytes, state.members.size());
        for (size_t j = 0; j < state.members.size(); ++j)
        {
            auto member = state.members[j]; member.runtime.globals = state.runtime.runtime.globals;
            const auto encoded = mDefinitions[i].members[j].script->encode(member);
            word(bytes, encoded.size()); bytes.insert(bytes.end(), encoded.begin(), encoded.end());
        }
        progression(bytes, state, true);
        sourceWait(bytes, state);
        word(bytes, state.deathCursor);
        word(bytes, state.reservedLife); word(bytes, state.reservationTick);
        conversation(bytes, state);
        npcs(bytes, state);
        word(bytes, state.encounterLife);
        word(bytes, state.encounterReturned);
        word(bytes, state.encounterEnabled);
        word(bytes, bool(state.relocation));
        if (state.relocation)
        {
            for (float value : state.relocation->origin) word(bytes, std::bit_cast<uint32_t>(value));
            for (float value : state.relocation->position) word(bytes, std::bit_cast<uint32_t>(value));
            word(bytes, std::bit_cast<uint32_t>(state.relocation->yaw));
        }
        activity(bytes, state, true);
        items(bytes, state);
        party(bytes, state);
        foreignStates(bytes, state);
        require(bytes.size() <= MaximumImageBytes);
        return bytes;
    }

    PersonalScripts::Instance PersonalScripts::restoreInstance(std::span<const char> bytes, size_t i) const
    {
        require(i < mDefinitions.size() && bytes.size() <= MaximumImageBytes);
        Cursor preflight{bytes};
        preflight.take(72);
        const auto preSize = preflight.word(); require(preSize && preSize <= SharedWorldScript::MaximumImageBytes);
        preflight.take(8);
        preflight.take(preSize);
        require(preflight.word() == mDefinitions[i].members.size());
        for (size_t j = 0; j < mDefinitions[i].members.size(); ++j)
        {
            const auto memberSize = preflight.word();
            require(memberSize && memberSize <= SharedWorldScript::MaximumImageBytes); preflight.take(memberSize);
        }
        progression(preflight, nullptr, true);
        sourceWait(preflight, nullptr);
        require(preflight.word() <= MaximumLifeEvents);
        require(preflight.word() <= MaximumLifeEvents); preflight.take(8);
        conversation(preflight, nullptr);
        npcs(preflight, nullptr);
        preflight.take(8);
        require(preflight.word() <= 1);
        require(preflight.word() <= 1);
        const auto present = preflight.word(); require(present <= 1);
        if (present)
        {
            Instance::Relocation pose;
            const auto real = [&] {
                const auto bits = preflight.word(); require(bits <= UINT32_MAX);
                return std::bit_cast<float>(uint32_t(bits));
            };
            for (auto& value : pose.origin) value = real();
            for (auto& value : pose.position) value = real();
            pose.yaw = real(); pose.validate(true);
        }
        activity(preflight, nullptr, true);
        items(preflight, nullptr);
        party(preflight, nullptr);
        foreignStates(preflight, nullptr);
        require(preflight.bytes.empty());

        Cursor input{bytes};
        auto last = context(input); const auto event = input.word(), size = input.word();
        const auto scheduledTick = input.word();
        Instance entry{last, event, mDefinitions[i].script->restore(input.take(size)), scheduledTick};
        require(input.word() == mDefinitions[i].members.size());
        for (const auto& definition : mDefinitions[i].members)
        {
            const auto memberSize = input.word();
            auto member = definition.script->restore(input.take(memberSize));
            member.runtime.globals.clear(); entry.members.push_back(std::move(member));
        }
        progression(input, &entry, true);
        sourceWait(input, &entry);
        entry.deathCursor = input.word();
        entry.reservedLife = input.word(); entry.reservationTick = input.word();
        conversation(input, &entry);
        npcs(input, &entry);
        entry.encounterLife = input.word();
        { const auto returned = input.word(); require(returned <= 1); entry.encounterReturned = returned; }
        { const auto enabled = input.word(); require(enabled <= 1); entry.encounterEnabled = enabled; }
        if (input.word())
        {
            entry.relocation.emplace();
            for (auto& value : entry.relocation->origin) value = std::bit_cast<float>(uint32_t(input.word()));
            for (auto& value : entry.relocation->position) value = std::bit_cast<float>(uint32_t(input.word()));
            entry.relocation->yaw = std::bit_cast<float>(uint32_t(input.word()));
        }
        activity(input, &entry, true);
        items(input, &entry);
        party(input, &entry);
        foreignStates(input, &entry);
        validate(entry, i);
        require(encodeInstance(entry, i) == std::vector<char>(bytes.begin(), bytes.end()));
        return entry;
    }

    PersonalScripts::Prepared PersonalScripts::prepare(const State& before, const MWScript::ExecutionContext& execution,
        const MWWorld::ESMStore& content, const MWScript::ReferenceResolver& resolver, size_t budget,
        MWScript::ReferenceState* referenceState, std::span<const ESM::Global> readOnlyGlobals,
        std::span<const ESM::QuestState> extraQuests) const
    {
        Prepared prepared;
        auto& result = prepared.result;
        result.invocationTick = execution.invocation;
        try
        {
            execution.validate();
            require(before.size() == mDefinitions.size());
            const auto found = std::ranges::find_if(mDefinitions, [&](const auto& entry) {
                return entry.character == execution.character && entry.story == execution.story;
            });
            require(found != mDefinitions.end());
            const auto index = size_t(found - mDefinitions.begin());
            const auto& current = before[index]; validate(current, index);
            const uint64_t expectedScope = current.encounterLife && current.relocation && !current.encounterReturned
                ? (current.party.sharedScope ? current.party.sharedScope : index + 2)
                : 1;
            const bool hasSource = found->encounter && !found->stockDialogue;
            require(execution.ownership == current.last.ownership && execution.campaign == mCampaign
                && execution.physicalScope == expectedScope
                && (hasSource ? execution.sourceReference == found->encounter->reference && execution.sourceLife
                    && (!current.encounterLife || execution.sourceLife == current.encounterLife)
                    && !execution.causalEvent : !execution.sourceReference && !execution.sourceLife));
            result.script = current.runtime.runtime.script.mId;
            if (execution == current.last)
            { result.outcome = SharedWorldScript::Outcome::Committed; return prepared; }
            require(budget && budget <= MaximumInvocationsPerTransaction);
            require(current.last.invocation != std::numeric_limits<uint64_t>::max()
                && execution.invocation == current.last.invocation + 1
                && (!execution.causalEvent || execution.causalEvent > current.eventCursor));
            if (found->script->bankCapable())
                return prepareBank(before, index, execution, content, resolver, budget, referenceState,
                    {0, 7, 16}, readOnlyGlobals, extraQuests);
            auto invocation = found->script->prepare(current.runtime, execution, content, resolver);
            result = std::move(invocation.result);
            if (result.outcome != SharedWorldScript::Outcome::Committed || !result.executed) return prepared;
            prepared.state = before;
            prepared.state[index] = {execution, std::max(current.eventCursor, execution.causalEvent),
                std::move(invocation.state), current.scheduledTick};
            prepared.image = encode(prepared.state);
            prepared.invocations = 1;
        }
        catch (const std::exception& error)
        {
            result.outcome = SharedWorldScript::Outcome::Rejected; result.executed = false; result.presentation.clear();
            result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::prepareBank(const State& before, size_t index,
        const MWScript::ExecutionContext& execution, const MWWorld::ESMStore& content,
        const MWScript::ReferenceResolver& resolver, size_t budget, MWScript::ReferenceState* referenceState,
        MWScript::DialogueState::Stamp stamp, std::span<const ESM::Global> readOnlyGlobals,
        std::span<const ESM::QuestState> extraQuests, std::optional<size_t> onlyScriptIndex) const
    {
        Prepared prepared;
        auto& result = prepared.result;
        result.invocationTick = execution.invocation;
        try
        {
            (void)encode(before);
            prepared.state = before;
            auto& state = prepared.state[index];
            const auto& definition = mDefinitions[index];
            std::optional<MWScript::DialogueState> dialogue;
            if (mDialogues)
            {
                dialogue.emplace(execution, state.dialogue, definition.dialogues, true, definition.stockDialogue);
                dialogue->setExtraQuests(extraQuests);
            }
            Bank bank(execution, definition, state);
            std::optional<FilterContext> filterContext;
            std::optional<JournalText> journalText;
            if (dialogue)
            {
                filterContext.emplace(execution, content, resolver, bank, *dialogue, state.runtime.runtime.globals,
                    nullptr, std::string_view{}, std::nullopt, referenceState);
                filterContext->readOnlyGlobals = readOnlyGlobals;
                journalText.emplace(*filterContext, stamp);
                dialogue->setJournalText(*journalText);
            }
            const auto& scripts = bank.scripts;
            for (size_t i = 0; i < scripts.size(); ++i)
            {
                if (onlyScriptIndex ? (i != *onlyScriptIndex)
                    : (i > 0 && std::ranges::any_of(definition.activations,
                           [&](const auto& act) { return act.scriptIndex == i; })))
                    continue;
                auto& descriptor = bank.instances[i];
                if (!descriptor.mRunning) continue;
                require(prepared.invocations < budget);
                auto& member = i ? state.members[i - 1] : state.runtime;
                auto input = member;
                input.runtime.globals = state.runtime.runtime.globals;
                input.runtime.script.mRunning = descriptor.mRunning;
                input.runtime.script.mLocals.mVariables.clear();
                require(descriptor.mLocals.write(input.runtime.script.mLocals, scripts[i]->declarations()));
                ++prepared.invocations;
                auto invocation = scripts[i]->prepareBank(input, execution, content, resolver, bank, descriptor,
                    referenceState, dialogue ? &*dialogue : nullptr, readOnlyGlobals);
                result = std::move(invocation.result); result.presentation.clear();
                if (result.outcome != SharedWorldScript::Outcome::Committed || !result.executed)
                { prepared.state.clear(); if (!result.sourceWait) prepared.invocations = 0; result.executed = false; return prepared; }
                state.runtime.runtime.globals = std::move(invocation.state.runtime.globals);
                member.tick = invocation.state.tick;
            }
            bank.write(state);
            state.sourceWait.reset();
            state.lastTopic = {}; state.lastInfo = {}; state.lastChoice = -1;
            state.last = execution; state.eventCursor = std::max(state.eventCursor, execution.causalEvent);
            prepared.image = encode(prepared.state);
            prepared.invocations = std::max(size_t(1), prepared.invocations);
            result.outcome = SharedWorldScript::Outcome::Committed;
            result.executed = true; // The bank occurrence/marker commits even when all members are stopped.
        }
        catch (const std::exception& error)
        {
            prepared.state.clear(); prepared.image.clear(); prepared.invocations = 0;
            result.outcome = SharedWorldScript::Outcome::Rejected; result.executed = false; result.presentation.clear();
            result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    void PersonalScripts::Instance::Relocation::validate(bool crossCell) const
    {
        double distance = 0;
        for (size_t i = 0; i < 3; ++i)
        {
            require(std::isfinite(origin[i]) && std::isfinite(position[i])
                && std::abs(origin[i]) <= 1000000 && std::abs(position[i]) <= 1000000);
            const double delta = double(position[i]) - origin[i]; distance += delta * delta;
        }
        const double maxDisplacement = crossCell ? 262144. : 4096.;
        require(distance <= maxDisplacement * maxDisplacement && std::isfinite(yaw) && std::abs(yaw) <= 6.283186f);
    }

    const PersonalScripts::Instance::Relocation* PersonalScripts::relocation(const State& state, uint64_t character)
    {
        for (const auto& instance : state)
            if (instance.last.character == character && instance.relocation && !instance.encounterReturned)
                return &*instance.relocation;
        for (const auto& instance : state)
            if (instance.last.character == character && instance.party.partyId && !instance.party.suspended
                && instance.party.sharedScope > 1)
                for (const auto& peer : state)
                    if (peer.last.story == instance.last.story && peer.party.partyId == instance.party.partyId
                        && !peer.party.suspended && peer.relocation && !peer.encounterReturned)
                        return &*peer.relocation;
        return nullptr;
    }

    uint64_t PersonalScripts::physicalScope(const State& state, uint64_t character)
    {
        for (const auto& instance : state)
            if (instance.last.character == character && instance.encounterLife && !instance.encounterReturned)
                return instance.last.physicalScope;
        for (const auto& instance : state)
            if (instance.last.character == character && instance.party.partyId && !instance.party.suspended
                && instance.party.sharedScope > 1)
                return instance.party.sharedScope;
        return 1;
    }

    namespace
    {
        bool ownsSharedScope(const PersonalScripts::Instance& inst, bool stockDialogue)
        {
            return inst.encounterLife && !inst.encounterReturned && (!stockDialogue || bool(inst.relocation));
        }

        uint64_t activeRelocationScope(const PersonalScripts::State& state, uint64_t character)
        {
            for (const auto& instance : state)
                if (instance.last.character == character && instance.encounterLife && !instance.encounterReturned
                    && instance.relocation)
                    return instance.last.physicalScope;
            for (const auto& instance : state)
                if (instance.last.character == character && instance.party.partyId && !instance.party.suspended
                    && instance.party.sharedScope > 1)
                    for (const auto& peer : state)
                        if (peer.last.story == instance.last.story && peer.party.partyId == instance.party.partyId
                            && !peer.party.suspended && peer.relocation && !peer.encounterReturned)
                            return instance.party.sharedScope;
            return 1;
        }

        bool compatibleForParty(const PersonalScripts::Instance& a, const PersonalScripts::Instance& b)
        {
            const auto sameQuests = std::ranges::equal(a.dialogue.quests, b.dialogue.quests,
                [](const ESM::QuestState& x, const ESM::QuestState& y) {
                    return x.mTopic == y.mTopic && x.mState == y.mState && x.mFinished == y.mFinished;
                });
            if (a.encounterLife != b.encounterLife || a.encounterReturned != b.encounterReturned
                || a.encounterEnabled != b.encounterEnabled || a.relocation != b.relocation
                || bool(a.activity) != bool(b.activity) || bool(a.sourceWait) != bool(b.sourceWait)
                || a.choices != b.choices || !sameQuests
                || a.dialogue.topics != b.dialogue.topics
                || a.runtime.runtime.script.mRunning != b.runtime.runtime.script.mRunning
                || a.members.size() != b.members.size())
                return false;
            if (a.activity && (a.activity->escort != b.activity->escort
                    || a.activity->completed != b.activity->completed
                    || a.activity->effectivePackageType() != b.activity->effectivePackageType()
                    || a.activity->destinationCell != b.activity->destinationCell
                    || a.activity->wander != b.activity->wander
                    || a.activity->destination != b.activity->destination))
                return false;
            if (!a.choices.empty() && (a.dialogueRequest.speaker != b.dialogueRequest.speaker
                    || a.dialogueRequest.life != b.dialogueRequest.life
                    || a.dialogueRequest.topic != b.dialogueRequest.topic))
                return false;
            for (size_t m = 0; m < a.members.size(); ++m)
                if (a.members[m].runtime.script.mRunning != b.members[m].runtime.script.mRunning)
                    return false;
            return true;
        }
    }

    PersonalScripts::Prepared PersonalScripts::preparePartyEnroll(const State& before, uint64_t story, uint64_t partyId,
        uint64_t controller, uint64_t character, bool helper) const
    {
        Prepared prepared;
        try
        {
            require(story && partyId && controller && character);
            (void)encode(before);
            const auto cIt = std::ranges::find_if(before, [&](const auto& s) {
                return s.last.character == controller && s.last.story == story;
            });
            const auto tIt = std::ranges::find_if(before, [&](const auto& s) {
                return s.last.character == character && s.last.story == story;
            });
            require(cIt != before.end() && tIt != before.end());
            const size_t cIdx = size_t(cIt - before.begin());
            const size_t tIdx = size_t(tIt - before.begin());
            prepared.state = before;
            auto& cInst = prepared.state[cIdx];
            auto& tInst = prepared.state[tIdx];
            require(!mDefinitions[cIdx].stockDialogue && !cInst.party.suspended && !tInst.party.suspended && !tInst.party.partyId);
            for (const auto& s : prepared.state)
                if (s.last.story == story && s.party.partyId == partyId)
                    require(s.party.controller == controller);
            if (cIdx == tIdx)
            {
                require(!helper);
                const uint64_t nextPartyRev = cInst.party.partyRevision + 1;
                const uint64_t nextCtrlRev = cInst.party.controllerRevision + 1;
                cInst.party.partyId = partyId;
                cInst.party.partyRevision = nextPartyRev;
                cInst.party.controller = controller;
                cInst.party.controllerRevision = nextCtrlRev;
                cInst.party.helper = false;
                cInst.party.suspended = false;
                cInst.party.separated = false;
                cInst.party.sharedScope = ownsSharedScope(cInst, mStockDialogue) ? cIdx + 2 : 0;
                if (mDefinitions[cIdx].encounter)
                {
                    cInst.party.encounterReference = mDefinitions[cIdx].encounter->reference;
                    cInst.party.encounterLife = cInst.last.sourceLife ? cInst.last.sourceLife : 1;
                }
                if (cInst.party.sharedScope) cInst.last.physicalScope = cInst.party.sharedScope;
            }
            else
            {
                if (!cInst.party.partyId)
                {
                    cInst.party.partyId = partyId;
                    cInst.party.partyRevision = cInst.party.partyRevision + 1;
                    cInst.party.controller = controller;
                    cInst.party.controllerRevision = cInst.party.controllerRevision + 1;
                    cInst.party.helper = false;
                    cInst.party.suspended = false;
                    cInst.party.separated = false;
                }
                require(cInst.party.partyId == partyId && cInst.party.controller == controller && !cInst.party.helper);
                size_t memberCount = 0;
                for (const auto& s : prepared.state)
                    if (s.last.story == story && s.party.partyId == partyId) ++memberCount;
                require(memberCount < MaximumPartyMembers);
                if (!helper)
                    require(compatibleForParty(cInst, tInst));
                else
                    require((!tInst.encounterLife || tInst.encounterReturned) && tInst.choices.empty() && !tInst.sourceWait);
                const uint64_t nextPartyRev = std::max(cInst.party.partyRevision, tInst.party.partyRevision) + 1;
                const uint64_t nextCtrlRev = std::max(cInst.party.controllerRevision, tInst.party.controllerRevision);
                const uint64_t sharedScope = ownsSharedScope(cInst, mStockDialogue) ? cIdx + 2 : 0;
                tInst.party.partyId = partyId;
                tInst.party.helper = helper;
                tInst.party.suspended = false;
                tInst.party.separated = false;
                for (size_t i = 0; i < prepared.state.size(); ++i)
                {
                    auto& s = prepared.state[i];
                    if (s.last.story != story || s.party.partyId != partyId) continue;
                    s.party.partyRevision = nextPartyRev;
                    s.party.controller = controller;
                    s.party.controllerRevision = nextCtrlRev;
                    s.party.sharedScope = sharedScope;
                    if (mDefinitions[i].encounter)
                    {
                        s.party.encounterReference = mDefinitions[i].encounter->reference;
                        s.party.encounterLife = s.last.sourceLife ? s.last.sourceLife
                            : (cInst.last.sourceLife ? cInst.last.sourceLife : 1);
                    }
                    if (!s.party.helper && s.encounterLife && !s.encounterReturned && sharedScope)
                        s.last.physicalScope = sharedScope;
                }
            }
            prepared.image = encode(prepared.state);
            prepared.result.outcome = SharedWorldScript::Outcome::Committed;
            prepared.result.executed = true;
        }
        catch (const std::exception& error)
        {
            prepared.state.clear();
            prepared.image.clear();
            prepared.result.outcome = SharedWorldScript::Outcome::Rejected;
            prepared.result.executed = false;
            prepared.result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::preparePartyLeave(const State& before, uint64_t story,
        uint64_t actorCharacter, uint64_t targetCharacter, bool dissolve) const
    {
        Prepared prepared;
        try
        {
            require(story && actorCharacter && targetCharacter);
            (void)encode(before);
            const auto aIt = std::ranges::find_if(before, [&](const auto& s) {
                return s.last.character == actorCharacter && s.last.story == story;
            });
            const auto tIt = std::ranges::find_if(before, [&](const auto& s) {
                return s.last.character == targetCharacter && s.last.story == story;
            });
            require(aIt != before.end() && tIt != before.end());
            const size_t aIdx = size_t(aIt - before.begin());
            const size_t tIdx = size_t(tIt - before.begin());
            prepared.state = before;
            const uint64_t partyId = prepared.state[aIdx].party.partyId;
            require(partyId && prepared.state[tIdx].party.partyId == partyId);
            if (dissolve || aIdx != tIdx)
                require(prepared.state[aIdx].party.controller == actorCharacter && !prepared.state[aIdx].party.suspended);
            const uint64_t nextPartyRev = prepared.state[aIdx].party.partyRevision + 1;
            const uint64_t nextCtrlRev = prepared.state[aIdx].party.controllerRevision + 1;
            const auto removeMember = [&](size_t idx) {
                auto& m = prepared.state[idx];
                const bool wasHelper = m.party.helper;
                m.party.partyId = 0;
                m.party.partyRevision = nextPartyRev;
                m.party.controller = 0;
                m.party.controllerRevision = nextCtrlRev;
                m.party.helper = false;
                m.party.suspended = false;
                m.party.separated = !wasHelper;
                m.party.sharedScope = 0;
                m.last.physicalScope = (m.encounterLife && !m.encounterReturned) ? idx + 2 : 1;
            };
            if (dissolve)
            {
                for (size_t i = 0; i < prepared.state.size(); ++i)
                    if (prepared.state[i].last.story == story && prepared.state[i].party.partyId == partyId)
                        removeMember(i);
            }
            else
            {
                const bool targetWasController = prepared.state[tIdx].party.controller == targetCharacter;
                removeMember(tIdx);
                uint64_t sharedScope = 0;
                if (!targetWasController)
                    for (size_t i = 0; i < prepared.state.size(); ++i)
                        if (prepared.state[i].last.story == story && prepared.state[i].party.partyId == partyId
                            && prepared.state[i].last.character == prepared.state[i].party.controller
                            && ownsSharedScope(prepared.state[i], mStockDialogue))
                            sharedScope = i + 2;
                for (size_t i = 0; i < prepared.state.size(); ++i)
                {
                    auto& s = prepared.state[i];
                    if (s.last.story != story || s.party.partyId != partyId) continue;
                    s.party.partyRevision = nextPartyRev;
                    if (targetWasController)
                    {
                        s.party.controller = 0;
                        s.party.controllerRevision = nextCtrlRev;
                        s.party.sharedScope = 0;
                        if (s.encounterLife && !s.encounterReturned) s.last.physicalScope = i + 2;
                    }
                    else
                    {
                        s.party.sharedScope = sharedScope;
                        if (!s.party.helper && s.encounterLife && !s.encounterReturned)
                            s.last.physicalScope = sharedScope ? sharedScope : i + 2;
                    }
                }
            }
            prepared.image = encode(prepared.state);
            prepared.result.outcome = SharedWorldScript::Outcome::Committed;
            prepared.result.executed = true;
        }
        catch (const std::exception& error)
        {
            prepared.state.clear();
            prepared.image.clear();
            prepared.result.outcome = SharedWorldScript::Outcome::Rejected;
            prepared.result.executed = false;
            prepared.result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::preparePartyDisconnect(const State& before, uint64_t story,
        uint64_t character) const
    {
        Prepared prepared;
        try
        {
            require(story && character);
            (void)encode(before);
            const auto tIt = std::ranges::find_if(before, [&](const auto& s) {
                return s.last.character == character && s.last.story == story;
            });
            require(tIt != before.end());
            const size_t tIdx = size_t(tIt - before.begin());
            prepared.state = before;
            auto& target = prepared.state[tIdx];
            require(target.party.partyId && !target.party.suspended);
            const uint64_t partyId = target.party.partyId;
            const bool wasController = target.party.controller == character;
            const uint64_t nextPartyRev = target.party.partyRevision + 1;
            const uint64_t nextCtrlRev = target.party.controllerRevision + (wasController ? 1 : 0);
            target.party.suspended = true;
            for (size_t i = 0; i < prepared.state.size(); ++i)
            {
                auto& s = prepared.state[i];
                if (s.last.story != story || s.party.partyId != partyId) continue;
                s.party.partyRevision = nextPartyRev;
                if (wasController)
                {
                    s.party.controller = 0;
                    s.party.controllerRevision = nextCtrlRev;
                }
            }
            prepared.image = encode(prepared.state);
            prepared.result.outcome = SharedWorldScript::Outcome::Committed;
            prepared.result.executed = true;
        }
        catch (const std::exception& error)
        {
            prepared.state.clear();
            prepared.image.clear();
            prepared.result.outcome = SharedWorldScript::Outcome::Rejected;
            prepared.result.executed = false;
            prepared.result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::preparePartyResume(const State& before, uint64_t story,
        uint64_t character, bool asHelper) const
    {
        Prepared prepared;
        try
        {
            require(story && character);
            (void)encode(before);
            const auto tIt = std::ranges::find_if(before, [&](const auto& s) {
                return s.last.character == character && s.last.story == story;
            });
            require(tIt != before.end());
            const size_t tIdx = size_t(tIt - before.begin());
            prepared.state = before;
            auto& target = prepared.state[tIdx];
            require(target.party.partyId && target.party.suspended && target.party.controller
                && target.party.controller != character);
            const auto cIt = std::ranges::find_if(prepared.state, [&](const auto& s) {
                return s.last.character == target.party.controller && s.last.story == story;
            });
            require(cIt != prepared.state.end());
            const size_t cIdx = size_t(cIt - prepared.state.begin());
            const auto& cInst = prepared.state[cIdx];
            require(cInst.party.partyId == target.party.partyId && !cInst.party.suspended && !cInst.party.helper);
            if (!asHelper)
                require(compatibleForParty(cInst, target));
            else
                require((!target.encounterLife || target.encounterReturned) && target.choices.empty() && !target.sourceWait);
            const uint64_t partyId = target.party.partyId;
            const uint64_t nextPartyRev = target.party.partyRevision + 1;
            const uint64_t sharedScope = ownsSharedScope(cInst, mStockDialogue) ? cIdx + 2 : 0;
            target.party.suspended = false;
            target.party.helper = asHelper;
            target.party.separated = false;
            for (size_t i = 0; i < prepared.state.size(); ++i)
            {
                auto& s = prepared.state[i];
                if (s.last.story != story || s.party.partyId != partyId) continue;
                s.party.partyRevision = nextPartyRev;
                s.party.sharedScope = sharedScope;
                if (!s.party.helper && s.encounterLife && !s.encounterReturned && sharedScope)
                    s.last.physicalScope = sharedScope;
            }
            prepared.image = encode(prepared.state);
            prepared.result.outcome = SharedWorldScript::Outcome::Committed;
            prepared.result.executed = true;
        }
        catch (const std::exception& error)
        {
            prepared.state.clear();
            prepared.image.clear();
            prepared.result.outcome = SharedWorldScript::Outcome::Rejected;
            prepared.result.executed = false;
            prepared.result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::preparePartyController(const State& before, uint64_t story,
        uint64_t newController) const
    {
        Prepared prepared;
        try
        {
            require(story && newController);
            (void)encode(before);
            const auto tIt = std::ranges::find_if(before, [&](const auto& s) {
                return s.last.character == newController && s.last.story == story;
            });
            require(tIt != before.end());
            const size_t tIdx = size_t(tIt - before.begin());
            prepared.state = before;
            auto& target = prepared.state[tIdx];
            require(target.party.partyId && !target.party.suspended && !target.party.helper
                && target.party.controller != newController && !target.sourceWait && target.choices.empty());
            const uint64_t partyId = target.party.partyId;
            const uint64_t nextPartyRev = target.party.partyRevision + 1;
            const uint64_t nextCtrlRev = target.party.controllerRevision + 1;
            const uint64_t sharedScope = ownsSharedScope(target, mStockDialogue) ? tIdx + 2 : 0;
            for (size_t i = 0; i < prepared.state.size(); ++i)
            {
                auto& s = prepared.state[i];
                if (s.last.story != story || s.party.partyId != partyId) continue;
                s.party.partyRevision = nextPartyRev;
                s.party.controller = newController;
                s.party.controllerRevision = nextCtrlRev;
                s.party.sharedScope = sharedScope;
                if (!s.party.helper && s.encounterLife && !s.encounterReturned && sharedScope)
                    s.last.physicalScope = sharedScope;
            }
            prepared.image = encode(prepared.state);
            prepared.result.outcome = SharedWorldScript::Outcome::Committed;
            prepared.result.executed = true;
        }
        catch (const std::exception& error)
        {
            prepared.state.clear();
            prepared.image.clear();
            prepared.result.outcome = SharedWorldScript::Outcome::Rejected;
            prepared.result.executed = false;
            prepared.result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::prepareQuestItemAcquisition(const State& before, uint64_t story,
        uint64_t character, uint64_t sourceId, const ESM::RefId& item, int count, const MWWorld::ESMStore& content) const
    {
        Prepared prepared;
        try
        {
            require(story && character && sourceId && count > 0 && count <= MaximumItemTransferCount);
            validateInventoryItem(content, item);
            const auto record = MWWorld::inventoryItemRecord(content, item);
            require(record.mScript.empty() || MWWorld::requiresQuestItemAcquisition(record));
            (void)encode(before);
            const auto tIt = std::ranges::find_if(before, [&](const auto& s) {
                return s.last.character == character && s.last.story == story;
            });
            require(tIt != before.end());
            const size_t tIdx = size_t(tIt - before.begin());
            prepared.state = before;
            auto& inst = prepared.state[tIdx];
            require(inst.itemReceipts.size() < MaximumItemReceiptsPerStory);
            bool priorGrant = false;
            for (const auto& prev : inst.itemReceipts)
                if (prev.sourceKind == 3 && prev.sourceId == sourceId && prev.playerTarget && prev.item == item)
                {
                    if (prev.addition) priorGrant = true;
                }
            require(!priorGrant);
            auto found = std::ranges::find(inst.playerItems, item, &ItemBalance::item);
            if (found == inst.playerItems.end())
            {
                require(inst.playerItems.size() < MaximumTrackedItemsPerStory);
                inst.playerItems.push_back({item, 0});
                found = std::prev(inst.playerItems.end());
            }
            require(found->count <= MaximumItemTransferCount - count);
            found->count += count;
            const uint64_t receiptScope = mStockDialogue ? activeRelocationScope(before, character) : physicalScope(before, character);
            const ItemReceipt receipt{receiptScope, 3, sourceId, 1, true, true, item, count};
            inst.itemReceipts.push_back(receipt);
            prepared.itemTransfers.push_back({character, story, receipt});
            prepared.image = encode(prepared.state);
            prepared.result.outcome = SharedWorldScript::Outcome::Committed;
            prepared.result.executed = true;
        }
        catch (const std::exception& error)
        {
            prepared.state.clear();
            prepared.image.clear();
            prepared.itemTransfers.clear();
            prepared.result.outcome = SharedWorldScript::Outcome::Rejected;
            prepared.result.executed = false;
            prepared.result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::prepareForeignContainerTake(const State& before, uint64_t story,
        uint64_t character, uint64_t containerRef, const ESM::RefId& item, int count,
        const MWWorld::ESMStore& content) const
    {
        Prepared prepared;
        try
        {
            require(story && character && containerRef && count > 0 && count <= MaximumItemTransferCount);
            validateInventoryItem(content, item);
            (void)encode(before);
            const auto tIt = std::ranges::find_if(before, [&](const auto& s) {
                return s.last.character == character && s.last.story == story;
            });
            require(tIt != before.end());
            const size_t tIdx = size_t(tIt - before.begin());
            prepared.state = before;
            auto& inst = prepared.state[tIdx];
            auto fIt = std::ranges::find_if(inst.foreignStates, [&](const auto& f) {
                return f.reference == containerRef && f.isContainer;
            });
            require(fIt != inst.foreignStates.end());
            auto itemIt = std::ranges::find(fIt->items, item, &ItemBalance::item);
            require(itemIt != fIt->items.end() && itemIt->count >= count);
            itemIt->count -= count;
            if (itemIt->count == 0) fIt->items.erase(itemIt);
            require(inst.itemReceipts.size() < MaximumItemReceiptsPerStory);
            auto found = std::ranges::find(inst.playerItems, item, &ItemBalance::item);
            if (found == inst.playerItems.end())
            {
                require(inst.playerItems.size() < MaximumTrackedItemsPerStory);
                inst.playerItems.push_back({item, 0});
                found = std::prev(inst.playerItems.end());
            }
            require(found->count <= MaximumItemTransferCount - count);
            found->count += count;
            uint64_t step = 1;
            for (const auto& prev : inst.itemReceipts)
                if (prev.sourceKind == 4 && prev.sourceId == containerRef && prev.step >= step)
                    step = prev.step + 1;
            const uint64_t receiptScope = mStockDialogue ? activeRelocationScope(before, character) : physicalScope(before, character);
            const ItemReceipt receipt{receiptScope, 4, containerRef, step, true, true, item, count};
            inst.itemReceipts.push_back(receipt);
            prepared.itemTransfers.push_back({character, story, receipt});
            prepared.image = encode(prepared.state);
            prepared.result.outcome = SharedWorldScript::Outcome::Committed;
            prepared.result.executed = true;
            prepared.invocations = 1;
        }
        catch (const std::exception& error)
        {
            prepared.state.clear();
            prepared.image.clear();
            prepared.itemTransfers.clear();
            prepared.result.outcome = SharedWorldScript::Outcome::Rejected;
            prepared.result.executed = false;
            prepared.result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::prepareReturn(const State& before, uint64_t character,
        const MWWorld::ESMStore* content, uint64_t sourceLife) const
    {
        Prepared prepared;
        require(character);
        (void)encode(before);
        const auto found = std::ranges::find_if(before, [&](const auto& instance) {
            return instance.last.character == character && instance.encounterLife;
        });
        require(found != before.end());
        prepared.result.outcome = SharedWorldScript::Outcome::Committed;
        if (found->encounterReturned) return prepared;
        const auto index = size_t(found - before.begin());
        require(!found->activity || found->activity->completed || found->activity->effectivePackageType() == 0);
        if (found->relocation) require(sourceLife == found->encounterLife);
        const bool enable = !found->relocation;
        if (enable)
        {
            require(content && sourceLife == found->encounterLife);
            const auto& def = mDefinitions[index];
            const auto& binding = *def.encounter;
            const auto* npc = content->get<ESM::NPC>().find(binding.record);
            require(npc->mScript.empty() || def.script->initial().runtime.script.mId == npc->mScript
                || std::ranges::any_of(def.members, [&](const auto& member) {
                       return member.script->initial().runtime.script.mId == npc->mScript;
                   }));
            MWWorld::ManualRef restored(*content, binding.record);
            restored.getPtr().getRefData().disable();
            struct Restoration final : MWScript::ReferenceState, MWScript::ReferenceResolver
            {
                MWScript::ExecutionContext expected;
                MWWorld::Ptr source;
                void enable(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
                {
                    require(execution == expected && ptr.hasLiveReference() && ptr == source
                        && ptr.getType() == ESM::NPC::sRecordId);
                    source.getRefData().enable();
                }
                void disable(const MWScript::ExecutionContext&, const MWWorld::Ptr&) override
                { throw std::invalid_argument("Safe return admits only source Enable"); }
                bool disabled(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                { require(execution == expected && ptr == source); return !source.getRefData().isEnabled(); }
                MWWorld::Ptr resolve(const MWScript::ExecutionContext& execution, const ESM::RefId& id, bool activeOnly) const override
                {
                    require(execution == expected && (id.empty() || id == source.getCellRef().getRefId()));
                    return activeOnly && !source.getRefData().isEnabled() ? MWWorld::Ptr{} : source;
                }
            } scene;
            scene.expected = found->last; scene.source = restored.getPtr();
            MWScript::InterpreterContext context(nullptr, scene.expected, *content, scene,
                nullptr, nullptr, nullptr, nullptr, &scene);
            Interpreter::Interpreter interpreter; Interpreter::installOpcodes(interpreter);
            MWScript::Misc::installEnableOpcodes(interpreter);
            interpreter.run(mRestorations[index], context, 16, &prepared.result.trace);
            require(restored.getPtr().getRefData().isEnabled());
            prepared.invocations = 1;
        }
        prepared.state = before;
        prepared.state[index].encounterReturned = true;
        prepared.state[index].encounterEnabled = enable;
        prepared.state[index].last.physicalScope = index + 2;
        if (prepared.state[index].party.partyId)
        {
            const uint64_t partyId = prepared.state[index].party.partyId;
            const uint64_t story = prepared.state[index].last.story;
            uint64_t nextSharedScope = 0;
            for (size_t i = 0; i < prepared.state.size(); ++i)
                if (prepared.state[i].last.story == story && prepared.state[i].party.partyId == partyId
                    && !prepared.state[i].party.helper && prepared.state[i].encounterLife
                    && !prepared.state[i].encounterReturned)
                {
                    nextSharedScope = i + 2;
                    break;
                }
            for (size_t i = 0; i < prepared.state.size(); ++i)
            {
                auto& s = prepared.state[i];
                if (s.last.story != story || s.party.partyId != partyId) continue;
                s.party.sharedScope = nextSharedScope;
                if (!s.party.helper && s.encounterLife && !s.encounterReturned)
                    s.last.physicalScope = nextSharedScope ? nextSharedScope : i + 2;
            }
        }
        prepared.image = encode(prepared.state);
        prepared.result.executed = true;
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::prepareDialogue(const State& before,
        const MWScript::ExecutionContext& execution, const ESM::RefId& topic, int choice, int disposition,
        bool talkedToPlayer, std::string_view cellName, const MWWorld::ESMStore& content,
        const MWScript::ReferenceResolver& resolver, size_t budget, const MWMechanics::NpcStats* playerStats,
        std::optional<std::string_view> customClassName, const MWMechanics::NpcStats* speakerStats,
        std::optional<MWScript::DialogueState::Stamp> journalStamp, bool encounterPrepared,
        std::optional<std::span<const ItemBalance>> playerInventory, std::optional<int> clothingModifier,
        std::span<const ESM::Global> readOnlyGlobals, std::span<const ForeignTarget> foreignTargets,
        std::span<const DeathCount> deathCounts, std::optional<int> weatherScriptId, bool playerDetected,
        const SpeakerAiContext& speakerAi) const
    {
        return prepareDialogueImpl(before, execution, topic, choice, disposition, talkedToPlayer, cellName,
            content, resolver, budget, playerStats, customClassName, speakerStats,
            journalStamp.value_or(MWScript::DialogueState::Stamp{0, 7, 16}),
            encounterPrepared, playerInventory, clothingModifier, readOnlyGlobals, true, foreignTargets, deathCounts,
            weatherScriptId, playerDetected, speakerAi);
    }

    PersonalScripts::Prepared PersonalScripts::prepareDialogueImpl(const State& before,
        const MWScript::ExecutionContext& execution, const ESM::RefId& topic, int choice, int disposition,
        bool talkedToPlayer, std::string_view cellName, const MWWorld::ESMStore& content,
        const MWScript::ReferenceResolver& resolver, size_t budget, const MWMechanics::NpcStats* playerStats,
        std::optional<std::string_view> customClassName, const MWMechanics::NpcStats* speakerStats,
        std::optional<MWScript::DialogueState::Stamp> journalStamp, bool encounterPrepared,
        std::optional<std::span<const ItemBalance>> playerInventory, std::optional<int> clothingModifier,
        std::span<const ESM::Global> readOnlyGlobals, bool sealImage,
        std::span<const ForeignTarget> foreignTargets,
        std::span<const DeathCount> deathCounts,
        std::optional<int> weatherScriptId, bool playerDetected, const SpeakerAiContext& speakerAi) const
    {
        Prepared prepared; auto& result = prepared.result; result.invocationTick = execution.invocation;
        try
        {
            execution.validate(); (void)encode(before);
            const auto found = std::ranges::find_if(mDefinitions, [&](const auto& entry) {
                return entry.character == execution.character && entry.story == execution.story; });
            require(found != mDefinitions.end());
            const auto index = size_t(found - mDefinitions.begin()); const auto& current = before[index];
            const bool stockDialogue = found->stockDialogue;
            const bool encounters = found->encounter && !found->containerActivation && !found->activatorSource
                && execution.sourceReference == found->encounter->reference;
            const bool townGuest = found->encounter && !encounters
                && (mStockDialogue || found->containerActivation || found->activatorSource);
            require(!found->encounter || encounters || townGuest);
            const bool activeRelocatedScope = current.encounterLife && current.relocation && !current.encounterReturned;
            const uint64_t expectedScope = activeRelocatedScope
                ? (current.party.sharedScope ? current.party.sharedScope : index + 2)
                : 1;
            const uint64_t activeScope = mStockDialogue
                ? activeRelocationScope(before, execution.character)
                : physicalScope(before, execution.character);
            require(mDialogues && execution.campaign == mCampaign && execution.physicalScope == expectedScope
                && activeScope == expectedScope
                && execution.ownership == MWScript::ExecutionContext::Ownership::Character
                && execution.sourceReference && execution.sourceLife && execution.causalEvent
                && choice >= -1 && disposition >= 0 && disposition <= 100 && cellName.size() <= 256);
            require(!current.encounterLife || (activeRelocatedScope && execution.sourceLife == current.encounterLife));
            if (current.sourceWait) throw MWScript::ScriptContextUnavailable();
            result.script = current.runtime.runtime.script.mId;
            if (execution == current.last)
            {
                require(topic == current.lastTopic && choice == current.lastChoice);
                result.outcome = SharedWorldScript::Outcome::Committed; return prepared;
            }
            require(budget && budget <= MaximumInvocationsPerTransaction
                && current.last.invocation != UINT64_MAX && execution.invocation == current.last.invocation + 1
                && execution.causalEvent > current.eventCursor && current.runtime.tick != UINT64_MAX);
            prepared.state = before; auto& state = prepared.state[index];
            if (playerInventory && !stockDialogue)
                seedPlayerItems(content, state.playerItems, *playerInventory);
            auto runningExecution = execution;
            if (encounterPrepared || activeRelocatedScope)
                runningExecution.physicalScope = (current.party.sharedScope && !current.encounterReturned)
                    ? current.party.sharedScope
                    : index + 2;
            const bool scopedScene = encounters || townGuest;
            const auto origin = scopedScene ? resolver.resolve(execution, {}, false) : MWWorld::Ptr{};
            if (scopedScene) require(origin.hasLiveReference() && origin.getType() == ESM::NPC::sRecordId);
            struct Scene final : MWScript::ReferenceState
            {
                MWScript::ExecutionContext expected;
                MWWorld::Ptr source;
                bool prepared = false, removed = false, reservedByOther = false, guestOnly = false;
                bool relocated = false, activityChanged = false, goodbyeCalled = false, aiSettingChanged = false;
                bool sneakForced = false;
                bool relocations = false, activities = false, npcBanks = false;
                std::string_view playerCellName;
                std::optional<Instance::Activity> activity;
                ESM::RefId cell;
                std::array<float, 3> origin{};
                std::optional<Instance::Relocation> relocation;
                StoryItemTransaction items;
                std::span<const DeathCount> deaths;
                int deathCount(const MWScript::ExecutionContext& execution, const ESM::RefId& actorId) const override
                {
                    require(execution == expected && actorId.is<ESM::StringRefId>() && !actorId.empty()
                        && actorId.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                        && actorId.getRefIdString().find('\0') == std::string_view::npos);
                    const auto foundDeath = std::ranges::find(deaths, actorId, &DeathCount::record);
                    return foundDeath == deaths.end() ? 0 : foundDeath->count;
                }
                void setAiSetting(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, int setting, int value) override
                {
                    validate(execution, ptr);
                    require(npcBanks && !removed && setting >= 0 && setting <= 3 && value >= 0 && value <= 100);
                    aiSettingChanged = true;
                    if (worldMutations && worldMutations->size() < 32)
                        worldMutations->push_back({ WorldAiMutation::Kind::SetAiSetting, execution.character,
                            execution.sourceReference, ptr.getCellRef().getRefId(), {}, setting, value });
                }
                void setForceSneak(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, bool sneak) override
                {
                    validate(execution, ptr);
                    require(npcBanks && !removed);
                    sneakForced = sneak;
                }
                bool forceSneak(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                {
                    validate(execution, ptr);
                    require(npcBanks);
                    return sneakForced;
                }
                int itemCount(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, const ESM::RefId& item) const override
                {
                    require(npcBanks && execution == expected);
                    return items.itemCount(execution, ptr, item);
                }
                void addItem(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, const ESM::RefId& item, int count) override
                {
                    require(npcBanks && execution == expected);
                    items.addItem(execution, ptr, item, count);
                }
                void removeItem(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, const ESM::RefId& item, int count) override
                {
                    require(npcBanks && execution == expected);
                    items.removeItem(execution, ptr, item, count);
                }
                const ESM::Position& position(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                { validate(execution, ptr); require(relocations); return source.getRefData().getPosition(); }
                void position(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    const std::array<float, 3>& xyz, float yaw, const ESM::RefId& destination) override
                {
                    validate(execution, ptr);
                    require(!guestOnly && relocations && (!activities || npcBanks) && !removed && !activityChanged
                        && (!activity || npcBanks) && !reservedByOther
                        && (destination.empty() || destination == cell
                            || (npcBanks && items.content && cellExists(*items.content, destination.getRefIdString()))));
                    Instance::Relocation pose{origin, xyz, yaw}; pose.validate(npcBanks);
                    if (!prepared) throw EncounterPreparationRequired{};
                    relocation = pose;
                    relocated = true;
                    if (npcBanks) activity.reset();
                    auto p = source.getRefData().getPosition();
                    std::copy(xyz.begin(), xyz.end(), p.pos); p.rot[2] = yaw;
                    source.getRefData().setPosition(p);
                }
                void aiTravel(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    const std::array<float, 3>& destination, bool repeat, const ESM::RefId& follower, float duration) override
                {
                    aiPackage(execution, ptr, follower.empty() ? 1 : 2, destination, repeat, follower, duration, {});
                }
                void aiPackage(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, int packageType,
                    const std::array<float, 3>& destination, bool repeat, const ESM::RefId& follower, float duration,
                    std::string_view cellName, std::span<const unsigned char> idle = {}) override
                {
                    validate(execution, ptr);
                    require(!guestOnly && activities && !removed && !relocated && !reservedByOther);
                    const auto& p = source.getRefData().getPosition();
                    const std::array<float, 3> curPos{p.pos[0], p.pos[1], p.pos[2]};
                    require(packageType >= 0 && packageType <= 3 && std::isfinite(duration) && duration >= 0 && duration <= 720);
                    ESM::RefId destCell;
                    if (!cellName.empty())
                    {
                        require((packageType == 2 || packageType == 3) && items.content
                            && cellExists(*items.content, cellName));
                        destCell = ESM::RefId::stringRefId(cellName);
                    }
                    if (packageType == 0)
                        require(follower.empty() && idle.size() <= 8
                            && std::ranges::all_of(destination, [](float v) { return std::isfinite(v) && v == std::trunc(v) && v >= 0; })
                            && destination[0] <= INT16_MAX && destination[1] <= 720 && destination[2] <= 23);
                    else if (!idle.empty()) require(false);
                    else if (packageType == 1)
                        require(duration == 0 && follower.empty());
                    else
                        require(follower == ESM::RefId::stringRefId("player"));
                    const std::array<float, 3> targetPos = packageType == 0 ? curPos : destination;
                    Instance::Relocation target{origin, targetPos, 0}; target.validate(true);
                    if (!prepared) throw EncounterPreparationRequired{};
                    Instance::Activity next;
                    if (activity)
                    {
                        next.walkSpeed = activity->walkSpeed;
                        next.tick = activity->tick;
                        next.actorImage = activity->actorImage;
                    }
                    next.escort = (packageType == 2 || packageType == 3);
                    next.completed = false;
                    next.destination = targetPos;
                    next.destinationTimer = 2;
                    next.followDistance = 450;
                    next.steps = 0;
                    next.packageType = (packageType == 0 || packageType == 3 || !destCell.empty()) ? packageType : -1;
                    next.destinationCell = std::move(destCell);
                    if (packageType == 0)
                    {
                        next.wander = ESM::AIWander{int16_t(destination[0]), int16_t(destination[1]),
                            uint8_t(destination[2]), {}, uint8_t(repeat)};
                        std::copy(idle.begin(), idle.end(), next.wander->mIdle);
                    }
                    activity = std::move(next);
                    if (!relocation)
                        relocation = Instance::Relocation{origin, curPos, p.rot[2]};
                    activityChanged = true;
                }
                bool aiPackageDone(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                {
                    validate(execution, ptr);
                    require(npcBanks);
                    return activity && activity->completed;
                }
                int currentAiPackage(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                {
                    validate(execution, ptr);
                    require(npcBanks);
                    return activity ? activity->effectivePackageType() : -1;
                }
                bool pcCell(const MWScript::ExecutionContext& execution, std::string_view name) const override
                {
                    require(npcBanks && execution == expected && !name.empty()
                        && name.size() <= MWScript::ExecutionContext::MaximumReferenceNameBytes
                        && name.find('\0') == std::string_view::npos);
                    return !playerCellName.empty()
                        && Misc::StringUtils::ciCompareLen(name, playerCellName, name.length()) == 0;
                }
                float distance(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& from,
                    const ESM::RefId& toId) const override
                {
                    require(npcBanks && execution == expected && items.resolver);
                    const auto to = items.resolver->resolve(execution, toId, false);
                    const auto player = items.resolver->resolve(execution, ESM::RefId::stringRefId("player"), false);
                    require((from == source && to == player) || (from == player && to == source));
                    const auto& a = from.getRefData().getPosition().pos;
                    const auto& b = to.getRefData().getPosition().pos;
                    const double dx = double(a[0]) - b[0], dy = double(a[1]) - b[1], dz = double(a[2]) - b[2];
                    const float dist = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
                    require(std::isfinite(dist));
                    return dist;
                }
                void forceGreeting(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
                {
                    validate(execution, ptr);
                    require(npcBanks && !removed);
                    if (worldMutations && worldMutations->size() < 32)
                        worldMutations->push_back({ WorldAiMutation::Kind::ForceGreeting, execution.character,
                            execution.sourceReference, ptr.getCellRef().getRefId() });
                }
                void startCombat(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    const ESM::RefId& target) override
                {
                    validate(execution, ptr);
                    require(worldMutations && worldMutations->size() < 32);
                    worldMutations->push_back({ WorldAiMutation::Kind::StartCombat, execution.character,
                        execution.sourceReference, ptr.getCellRef().getRefId(), target });
                }
                void stopCombat(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
                {
                    validate(execution, ptr);
                    require(worldMutations && worldMutations->size() < 32);
                    worldMutations->push_back({ WorldAiMutation::Kind::StopCombat, execution.character,
                        execution.sourceReference, ptr.getCellRef().getRefId() });
                }
                void modAiSetting(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    int setting, int delta) override
                {
                    validate(execution, ptr);
                    require(worldMutations && worldMutations->size() < 32 && setting >= 0 && setting <= 3);
                    worldMutations->push_back({ WorldAiMutation::Kind::ModAiSetting, execution.character,
                        execution.sourceReference, ptr.getCellRef().getRefId(), {}, setting, delta });
                }
                int getAiSetting(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    int setting) const override
                {
                    validate(execution, ptr);
                    require(setting >= 0 && setting <= 3);
                    if (setting == 0) return speakerAi.hello;
                    if (setting == 1) return speakerAi.fight;
                    if (setting == 2) return speakerAi.flee;
                    return speakerAi.alarm;
                }
                void aiActivate(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    const ESM::RefId& target, bool) override
                {
                    validate(execution, ptr);
                    require(worldMutations && worldMutations->size() < 32 && !target.empty());
                    worldMutations->push_back({ WorldAiMutation::Kind::AiActivate, execution.character,
                        execution.sourceReference, ptr.getCellRef().getRefId(), target });
                }
                void face(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    float x, float y) override
                {
                    validate(execution, ptr);
                    require(worldMutations && worldMutations->size() < 32 && std::isfinite(x) && std::isfinite(y));
                    worldMutations->push_back({ WorldAiMutation::Kind::Face, execution.character,
                        execution.sourceReference, ptr.getCellRef().getRefId(), {}, 0, 0, x, y });
                }
                bool getDetected(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    const ESM::RefId&) const override { validate(execution, ptr); return playerDetected; }
                bool getLineOfSight(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    const ESM::RefId&) const override { validate(execution, ptr); return speakerAi.lineOfSight; }
                bool getTarget(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    const ESM::RefId& target) const override
                {
                    validate(execution, ptr);
                    if (target == "player") return speakerAi.combatTargetIsPlayer;
                    return !speakerAi.combatTargetRecord.empty() && speakerAi.combatTargetRecord == target;
                }
                bool getAttacked(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                { validate(execution, ptr); return speakerAi.attacked; }
                int getPcCrimeLevel(const MWScript::ExecutionContext& execution) const override
                { require(execution == expected); return playerStats ? playerStats->getBounty() : 0; }
                void setPcCrimeLevel(const MWScript::ExecutionContext& execution, int value) override
                {
                    require(execution == expected && worldMutations && worldMutations->size() < 32 && value >= 0 && value <= 10'000'000);
                    worldMutations->push_back({ WorldAiMutation::Kind::SetPcCrimeLevel, execution.character,
                        execution.sourceReference, {}, {}, 0, value });
                }
                void modPcCrimeLevel(const MWScript::ExecutionContext& execution, int delta) override
                {
                    require(execution == expected && worldMutations && worldMutations->size() < 32);
                    worldMutations->push_back({ WorldAiMutation::Kind::ModPcCrimeLevel, execution.character,
                        execution.sourceReference, {}, {}, 0, delta });
                }
                void payFine(const MWScript::ExecutionContext& execution, bool confiscateStolen) override
                {
                    require(execution == expected && worldMutations && worldMutations->size() < 32);
                    worldMutations->push_back({ confiscateStolen ? WorldAiMutation::Kind::PayFine : WorldAiMutation::Kind::PayFineThief,
                        execution.character, execution.sourceReference });
                }
                void goToJail(const MWScript::ExecutionContext& execution) override
                {
                    require(execution == expected && worldMutations && worldMutations->size() < 32);
                    worldMutations->push_back({ WorldAiMutation::Kind::GoToJail, execution.character,
                        execution.sourceReference });
                }
                bool getPcInJail(const MWScript::ExecutionContext& execution) const override
                { require(execution == expected); return speakerAi.inJail; }
                const MWMechanics::NpcStats* playerStats = nullptr;
                SpeakerAiContext speakerAi;
                bool playerDetected = true;
                std::vector<WorldAiMutation>* worldMutations = nullptr;
                void goodbye(const MWScript::ExecutionContext& execution) override
                {
                    require(npcBanks && execution == expected);
                    goodbyeCalled = true;
                }
                void enable(const MWScript::ExecutionContext&, const MWWorld::Ptr&) override
                { throw std::invalid_argument("Enable requires safe-return restoration admission"); }
                void validate(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const
                {
                    require(execution == expected && ptr.hasLiveReference() && ptr == source
                        && ptr.getType() == ESM::NPC::sRecordId);
                }
                void disable(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
                {
                    validate(execution, ptr);
                    require(!guestOnly && (!activities || npcBanks) && !relocated && !activityChanged
                        && ((!relocation && !activity) || npcBanks) && !reservedByOther);
                    if (!prepared) throw EncounterPreparationRequired{};
                    removed = true;
                    relocation.reset();
                    activity.reset();
                    source.getRefData().disable();
                }
                bool disabled(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                { validate(execution, ptr); return removed; }
            } scene;
            std::optional<MWWorld::ManualRef> privateSource;
            std::vector<std::unique_ptr<MWWorld::ManualRef>> foreignRefs;
            std::vector<std::unique_ptr<ForeignTargetAdapter>> foreignAdapters;
            struct Resolver final : MWScript::ReferenceResolver
            {
                const MWScript::ReferenceResolver& upstream;
                Scene& scene;
                MWWorld::Ptr origin;
                MWScript::ExecutionContext originExecution;
                const std::vector<std::unique_ptr<ForeignTargetAdapter>>* foreign = nullptr;
                Resolver(const MWScript::ReferenceResolver& resolver, Scene& state, MWWorld::Ptr ptr,
                    MWScript::ExecutionContext execution)
                    : upstream(resolver), scene(state), origin(ptr), originExecution(execution) {}
                MWWorld::Ptr resolve(const MWScript::ExecutionContext& execution, const ESM::RefId& id, bool activeOnly) const override
                {
                    require(execution == scene.expected);
                    if (foreign && !id.empty() && id != "player")
                    {
                        for (const auto& adapter : *foreign)
                            if (adapter->binding.record == id)
                                return activeOnly && adapter->isDisabled() ? MWWorld::Ptr{} : adapter->targetPtr;
                    }
                    auto ptr = upstream.resolve(originExecution, id, activeOnly);
                    if (id != "player" && ptr == origin)
                        return activeOnly && scene.removed ? MWWorld::Ptr{} : scene.source;
                    return ptr;
                }
            } scopedResolver(resolver, scene, origin, execution);
            scopedResolver.foreign = &foreignAdapters;
            if (scopedScene)
            {
                if (encounters)
                    require(execution.sourceReference == found->encounter->reference
                        && origin.getCellRef().getRefId() == found->encounter->record && origin.getRefData().isEnabled());
                else
                    require(origin.getRefData().isEnabled());
                const ESM::RefId speakerRecord = origin.getCellRef().getRefId();
                privateSource.emplace(content, speakerRecord);
                privateSource->getPtr().getCellRef() = origin.getCellRef();
                ESM::Position sourcePose = origin.getRefData().getPosition();
                if (activeRelocatedScope)
                {
                    std::copy(current.relocation->position.begin(), current.relocation->position.end(), sourcePose.pos);
                    sourcePose.rot[2] = current.relocation->yaw;
                }
                privateSource->getPtr().getRefData().setPosition(sourcePose);
                scene.expected = runningExecution; scene.source = privateSource->getPtr();
                scene.guestOnly = townGuest;
                scene.prepared = encounterPrepared || activeRelocatedScope;
                scene.reservedByOther = encounters && !reservationAllows(before, execution.sourceLife, execution.character, execution.sourceReference);
                scene.relocations = scene.activities = scene.npcBanks = true;
                scene.playerCellName = cellName;
                scene.cell = found->encounter->cell;
                scene.deaths = deathCounts;
                scene.playerStats = playerStats;
                scene.speakerAi = speakerAi;
                scene.playerDetected = playerDetected;
                scene.worldMutations = &prepared.worldAiMutations;
                if (activeRelocatedScope)
                {
                    scene.origin = current.relocation->origin;
                    scene.relocation = current.relocation;
                    scene.activity = current.activity;
                }
                else
                    std::copy(std::begin(origin.getRefData().getPosition().pos), std::end(origin.getRefData().getPosition().pos), scene.origin.begin());
                scene.items = {&content, &scopedResolver, speakerRecord, execution.character, execution.story,
                    execution.sourceReference, 1, scene.source, &state.playerItems, &state.npcItems, &state.itemReceipts,
                    &prepared.itemTransfers};
            }

            const MWScript::ReferenceResolver& runningResolver = scopedScene ? scopedResolver : resolver;
            std::optional<MWScript::ReferenceStateRouter> referenceEffects;
            if (scopedScene)
            {
                std::vector<MWScript::ReferenceStateRouter::Binding> targets{{scene.source, &scene}};
                if (auto player = runningResolver.resolve(runningExecution, ESM::RefId::stringRefId("player"), false);
                    player.hasLiveReference())
                    targets.push_back({player, &scene});
                require(foreignTargets.size() <= MaximumForeignTargetsPerStory);
                const ESM::RefId speakerRecord = origin.getCellRef().getRefId();
                std::vector<ESM::RefId> boundForeignIds;
                for (const auto& ft : foreignTargets)
                {
                    if (!ft.reference || ft.record.empty() || ft.record == "player"
                        || ft.record == speakerRecord
                        || std::ranges::find(boundForeignIds, ft.record) != boundForeignIds.end())
                        continue;
                    if (ft.isContainer ? !content.get<ESM::Container>().search(ft.record)
                                       : !content.get<ESM::NPC>().search(ft.record))
                        continue;
                    boundForeignIds.push_back(ft.record);
                    auto ownedRef = std::make_unique<MWWorld::ManualRef>(content, ft.record);
                    auto ptr = ownedRef->getPtr();
                    ESM::Position fpose = ft.position;
                    const auto existing = std::ranges::find(state.foreignStates, ft.reference,
                        &Instance::ForeignState::reference);
                    if (existing != state.foreignStates.end())
                    {
                        if (existing->disabled) ptr.getRefData().disable();
                        if (existing->relocation)
                        {
                            std::copy(existing->relocation->position.begin(), existing->relocation->position.end(), fpose.pos);
                            fpose.rot[2] = existing->relocation->yaw;
                        }
                    }
                    ptr.getRefData().setPosition(fpose);
                    auto adapter = std::make_unique<ForeignTargetAdapter>();
                    adapter->expected = runningExecution;
                    adapter->targetPtr = ptr;
                    adapter->resolver = &runningResolver;
                    adapter->content = &content;
                    adapter->binding = ft;
                    adapter->staged = &state.foreignStates;
                    targets.push_back({ptr, adapter.get()});
                    foreignRefs.push_back(std::move(ownedRef));
                    foreignAdapters.push_back(std::move(adapter));
                }
                referenceEffects.emplace(runningExecution, scene, targets);
            }
            struct StockReferenceState final : MWScript::ReferenceState
            {
                MWScript::ExecutionContext expected;
                const MWScript::ReferenceResolver* resolver = nullptr;
                const MWWorld::ESMStore* store = nullptr;
                std::string_view playerCellName;
                std::optional<std::span<const ItemBalance>> playerInventory;
                std::span<const DeathCount> deaths;
                const MWMechanics::NpcStats* playerStats = nullptr;
                SpeakerAiContext speakerAi;
                bool playerDetected = true;
                std::vector<Prepared::StagedItemTransfer>* itemTransfers = nullptr;
                std::vector<WorldAiMutation>* worldMutations = nullptr;
                int32_t stagedBounty = 0;
                bool hasBountyOverride = false;
                uint64_t transferStep = 0;
                bool goodbyeCalled = false;
                void pushMutation(WorldAiMutation m)
                {
                    require(worldMutations && worldMutations->size() < 32);
                    m.character = expected.character;
                    m.actorPlacement = expected.sourceReference;
                    worldMutations->push_back(std::move(m));
                }
                void enable(const MWScript::ExecutionContext&, const MWWorld::Ptr&) override
                { throw std::invalid_argument("Stock dialogue cannot enable references"); }
                void disable(const MWScript::ExecutionContext&, const MWWorld::Ptr&) override
                { throw std::invalid_argument("Stock dialogue cannot disable references"); }
                bool disabled(const MWScript::ExecutionContext& exec, const MWWorld::Ptr&) const override
                { require(exec == expected); return false; }
                int deathCount(const MWScript::ExecutionContext& exec, const ESM::RefId& actorId) const override
                {
                    require(exec == expected && actorId.is<ESM::StringRefId>() && !actorId.empty()
                        && actorId.getRefIdString().size() <= MWScript::WorldScript::MaximumNameBytes
                        && actorId.getRefIdString().find('\0') == std::string_view::npos);
                    const auto foundDeath = std::ranges::find(deaths, actorId, &DeathCount::record);
                    return foundDeath == deaths.end() ? 0 : foundDeath->count;
                }
                int itemCount(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr,
                    const ESM::RefId& item) const override
                {
                    require(exec == expected && resolver);
                    const auto playerPtr = resolver->resolve(exec, ESM::RefId::stringRefId("player"), false);
                    if (ptr != playerPtr || !playerInventory) return 0;
                    const auto foundItem = std::ranges::find(*playerInventory, item, &ItemBalance::item);
                    int count = foundItem == playerInventory->end() ? 0 : foundItem->count;
                    if (itemTransfers)
                        for (const auto& t : *itemTransfers)
                            if (t.receipt.playerTarget && t.receipt.item == item)
                                count += t.receipt.addition ? t.receipt.count : -t.receipt.count;
                    return std::max(0, count);
                }
                void addItem(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr,
                    const ESM::RefId& item, int count) override
                {
                    require(exec == expected && resolver && store && itemTransfers
                        && count > 0 && count <= MaximumItemTransferCount
                        && itemTransfers->size() < MaximumItemReceiptsPerStory);
                    const auto playerPtr = resolver->resolve(exec, ESM::RefId::stringRefId("player"), false);
                    require(ptr == playerPtr);
                    ItemReceipt receipt{ 1, 1, exec.sourceReference, ++transferStep, true, true, item, count };
                    itemTransfers->push_back({ exec.character, exec.story, receipt, std::nullopt });
                }
                void removeItem(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr,
                    const ESM::RefId& item, int count) override
                {
                    require(exec == expected && resolver && store && itemTransfers
                        && count >= 0 && count <= MaximumItemTransferCount
                        && itemTransfers->size() < MaximumItemReceiptsPerStory);
                    if (count == 0) return;
                    const auto playerPtr = resolver->resolve(exec, ESM::RefId::stringRefId("player"), false);
                    require(ptr == playerPtr);
                    const int available = itemCount(exec, ptr, item);
                    const int actual = std::min(count, available);
                    if (actual <= 0) return;
                    ItemReceipt receipt{ 1, 1, exec.sourceReference, ++transferStep, true, false, item, actual };
                    itemTransfers->push_back({ exec.character, exec.story, receipt, std::nullopt });
                }
                bool pcCell(const MWScript::ExecutionContext& exec, std::string_view name) const override
                {
                    require(exec == expected && !name.empty()
                        && name.size() <= MWScript::ExecutionContext::MaximumReferenceNameBytes
                        && name.find('\0') == std::string_view::npos);
                    return !playerCellName.empty()
                        && Misc::StringUtils::ciCompareLen(name, playerCellName, name.length()) == 0;
                }
                void goodbye(const MWScript::ExecutionContext& exec) override
                {
                    require(exec == expected);
                    goodbyeCalled = true;
                }
                void startCombat(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr,
                    const ESM::RefId& target) override
                {
                    require(exec == expected && ptr.hasLiveReference());
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::StartCombat;
                    m.actorRecord = ptr.getCellRef().getRefId();
                    m.targetRecord = target;
                    pushMutation(std::move(m));
                }
                void stopCombat(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr) override
                {
                    require(exec == expected && ptr.hasLiveReference());
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::StopCombat;
                    m.actorRecord = ptr.getCellRef().getRefId();
                    pushMutation(std::move(m));
                }
                void setAiSetting(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr,
                    int setting, int value) override
                {
                    require(exec == expected && ptr.hasLiveReference() && setting >= 0 && setting <= 3);
                    const int clamped = std::clamp(value, 0, 100);
                    if (setting == 0) speakerAi.hello = clamped;
                    else if (setting == 1) speakerAi.fight = clamped;
                    else if (setting == 2) speakerAi.flee = clamped;
                    else if (setting == 3) speakerAi.alarm = clamped;
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::SetAiSetting;
                    m.actorRecord = ptr.getCellRef().getRefId();
                    m.setting = setting;
                    m.value = clamped;
                    pushMutation(std::move(m));
                }
                void modAiSetting(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr,
                    int setting, int delta) override
                {
                    require(exec == expected && ptr.hasLiveReference() && setting >= 0 && setting <= 3);
                    if (setting == 0) speakerAi.hello = std::clamp(speakerAi.hello + delta, 0, 100);
                    else if (setting == 1) speakerAi.fight = std::clamp(speakerAi.fight + delta, 0, 100);
                    else if (setting == 2) speakerAi.flee = std::clamp(speakerAi.flee + delta, 0, 100);
                    else if (setting == 3) speakerAi.alarm = std::clamp(speakerAi.alarm + delta, 0, 100);
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::ModAiSetting;
                    m.actorRecord = ptr.getCellRef().getRefId();
                    m.setting = setting;
                    m.value = delta;
                    pushMutation(std::move(m));
                }
                int getAiSetting(const MWScript::ExecutionContext& exec, const MWWorld::Ptr&,
                    int setting) const override
                {
                    require(exec == expected && setting >= 0 && setting <= 3);
                    if (setting == 0) return speakerAi.hello;
                    if (setting == 1) return speakerAi.fight;
                    if (setting == 2) return speakerAi.flee;
                    return speakerAi.alarm;
                }
                void forceGreeting(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr) override
                {
                    require(exec == expected && ptr.hasLiveReference());
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::ForceGreeting;
                    m.actorRecord = ptr.getCellRef().getRefId();
                    pushMutation(std::move(m));
                }
                void aiActivate(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr,
                    const ESM::RefId& target, bool) override
                {
                    require(exec == expected && ptr.hasLiveReference() && !target.empty());
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::AiActivate;
                    m.actorRecord = ptr.getCellRef().getRefId();
                    m.targetRecord = target;
                    pushMutation(std::move(m));
                }
                void face(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr,
                    float x, float y) override
                {
                    require(exec == expected && ptr.hasLiveReference() && std::isfinite(x) && std::isfinite(y));
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::Face;
                    m.actorRecord = ptr.getCellRef().getRefId();
                    m.x = x;
                    m.y = y;
                    pushMutation(std::move(m));
                }
                bool getDetected(const MWScript::ExecutionContext& exec, const MWWorld::Ptr&,
                    const ESM::RefId&) const override
                {
                    require(exec == expected);
                    return playerDetected;
                }
                bool getLineOfSight(const MWScript::ExecutionContext& exec, const MWWorld::Ptr&,
                    const ESM::RefId&) const override
                {
                    require(exec == expected);
                    return speakerAi.lineOfSight;
                }
                bool getTarget(const MWScript::ExecutionContext& exec, const MWWorld::Ptr&,
                    const ESM::RefId& target) const override
                {
                    require(exec == expected);
                    if (target == "player") return speakerAi.combatTargetIsPlayer;
                    return !speakerAi.combatTargetRecord.empty() && speakerAi.combatTargetRecord == target;
                }
                bool getAttacked(const MWScript::ExecutionContext& exec, const MWWorld::Ptr&) const override
                {
                    require(exec == expected);
                    return speakerAi.attacked;
                }
                int getPcCrimeLevel(const MWScript::ExecutionContext& exec) const override
                {
                    require(exec == expected);
                    if (hasBountyOverride) return stagedBounty;
                    return playerStats ? playerStats->getBounty() : 0;
                }
                void setPcCrimeLevel(const MWScript::ExecutionContext& exec, int value) override
                {
                    require(exec == expected && value >= 0 && value <= 10'000'000);
                    stagedBounty = value;
                    hasBountyOverride = true;
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::SetPcCrimeLevel;
                    m.value = value;
                    pushMutation(std::move(m));
                }
                void modPcCrimeLevel(const MWScript::ExecutionContext& exec, int delta) override
                {
                    require(exec == expected);
                    const int cur = getPcCrimeLevel(exec);
                    stagedBounty = std::clamp(cur + delta, 0, 10'000'000);
                    hasBountyOverride = true;
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::ModPcCrimeLevel;
                    m.value = delta;
                    pushMutation(std::move(m));
                }
                void payFine(const MWScript::ExecutionContext& exec, bool confiscateStolen) override
                {
                    require(exec == expected);
                    stagedBounty = 0;
                    hasBountyOverride = true;
                    WorldAiMutation m;
                    m.kind = confiscateStolen ? WorldAiMutation::Kind::PayFine : WorldAiMutation::Kind::PayFineThief;
                    pushMutation(std::move(m));
                }
                void goToJail(const MWScript::ExecutionContext& exec) override
                {
                    require(exec == expected);
                    stagedBounty = 0;
                    hasBountyOverride = true;
                    WorldAiMutation m;
                    m.kind = WorldAiMutation::Kind::GoToJail;
                    pushMutation(std::move(m));
                }
                bool getPcInJail(const MWScript::ExecutionContext& exec) const override
                {
                    require(exec == expected);
                    return speakerAi.inJail;
                }
            } stockReferenceState;
            MWScript::ReferenceState* activeReferenceState = referenceEffects ? static_cast<MWScript::ReferenceState*>(&*referenceEffects) : nullptr;
            if (!activeReferenceState && stockDialogue)
            {
                stockReferenceState.expected = runningExecution;
                stockReferenceState.resolver = &runningResolver;
                stockReferenceState.store = &content;
                stockReferenceState.playerCellName = cellName;
                stockReferenceState.playerInventory = playerInventory;
                stockReferenceState.deaths = deathCounts;
                stockReferenceState.playerStats = playerStats;
                stockReferenceState.speakerAi = speakerAi;
                stockReferenceState.playerDetected = playerDetected;
                stockReferenceState.itemTransfers = &prepared.itemTransfers;
                stockReferenceState.worldMutations = &prepared.worldAiMutations;
                activeReferenceState = &stockReferenceState;
            }
            std::vector<ESM::QuestState> extraQuests;
            for (const auto& other : before)
                if (other.last.character == execution.character && other.last.story != execution.story)
                    for (const auto& q : other.dialogue.quests)
                        if (std::ranges::none_of(found->dialogues, [&](const auto& d) {
                                return d.mType == ESM::Dialogue::Journal && d.mId == q.mTopic;
                            })
                            && std::ranges::find(extraQuests, q.mTopic, &ESM::QuestState::mTopic) == extraQuests.end())
                            extraQuests.push_back(q);
            MWScript::DialogueState dialogue(runningExecution, state.dialogue, found->dialogues, true, stockDialogue);
            dialogue.setExtraQuests(extraQuests);
            const bool greeting = stockDialogue && topic == ESM::RefId::stringRefId(StockDialogueGreeting);
            const ESM::Dialogue* record = greeting ? nullptr : &dialogue.record(topic, ESM::Dialogue::Topic);
            Bank bank(runningExecution, *found, state, stockDialogue ? &content : nullptr);
            // Player stats remain read-only. The source NPC snapshot has one
            // admitted result writer and restores this story's durable base.
            std::optional<MWMechanics::NpcStats> stats;
            if (playerStats) stats.emplace(*playerStats);
            FilterContext script(runningExecution, content, runningResolver, bank, dialogue, state.runtime.runtime.globals,
                stats ? &*stats : nullptr, cellName, customClassName, activeReferenceState);
            require(readOnlyGlobals.size() <= (stockDialogue ? 1024u : 128u));
            script.readOnlyGlobals = readOnlyGlobals;
            if (stockDialogue || townGuest)
            {
                script.peerStories = before;
                script.peerCharacter = execution.character;
            }
            JournalText journalText(script, journalStamp.value_or(MWScript::DialogueState::Stamp{}));
            dialogue.setJournalText(journalText);
            const auto actor = script.resolveReference({});
            const auto actorScript = actor.hasLiveReference() ? actor.getClass().getScript(actor) : ESM::RefId{};
            require(actor.hasLiveReference()
                && (actorScript.empty()
                    || (stockDialogue && content.get<ESM::Script>().search(actorScript) != nullptr)
                    || (townGuest && content.get<ESM::Script>().search(actorScript) != nullptr)
                    || std::ranges::any_of(bank.instances, [&](const auto& instance) {
                           return instance.mLocals.getScriptId() == actorScript;
                       })));
            require(!townGuest || actor.getCellRef().getRefId() != found->encounter->record);
            std::optional<MWMechanics::NpcStats> npcStats;
            auto ownedNpc = std::ranges::find(state.npcs, execution.sourceReference, &Instance::Npc::reference);
            if (ownedNpc == state.npcs.end())
                ownedNpc = std::ranges::find_if(state.npcs, [&](const auto& npc) {
                    return !npc.reference && npc.record == actor.getCellRef().getRefId();
                });
            if (speakerStats)
            {
                require(actor.getType() == ESM::NPC::sRecordId);
                npcStats.emplace(*speakerStats);
                if (ownedNpc != state.npcs.end())
                {
                    require(ownedNpc->record == actor.getCellRef().getRefId() && ownedNpc->life <= execution.sourceLife);
                    npcStats->setBaseDisposition(ownedNpc->disposition);
                }
                for (const auto& npc : state.npcs)
                    if (npc.reference != execution.sourceReference && npc.record != actor.getCellRef().getRefId())
                        dialogue.seedNpcDisposition(npc.record, npc.disposition);
            }
            else require(ownedNpc == state.npcs.end());
            const int priorDisposition = npcStats ? npcStats->getBaseDisposition() : 0;
            {
                disposition = 0;
                const auto needsDisposition = [](const auto& candidate) {
                    return std::ranges::any_of(candidate.mInfo, [](const auto& info) { return info.mData.mDisposition != 0; });
                };
                if (stockDialogue
                        ? std::ranges::any_of(found->dialogues, [&](const auto& candidate) {
                              return (candidate.mType == ESM::Dialogue::Greeting
                                         || candidate.mType == ESM::Dialogue::Topic)
                                  && needsDisposition(candidate);
                          })
                        : (greeting ? std::ranges::any_of(found->dialogues, [&](const auto& candidate) {
                               return candidate.mType == ESM::Dialogue::Greeting && needsDisposition(candidate);
                           })
                                    : needsDisposition(*record)))
                {
                    require(stats && npcStats && actor.getType() == ESM::NPC::sRecordId);
                    const auto player = script.resolveReference(ESM::RefId::stringRefId("player"));
                    require(player.hasLiveReference() && player.getType() == ESM::NPC::sRecordId);
                    disposition = MWMechanics::derivedDisposition(*actor.get<ESM::NPC>()->mBase, *npcStats,
                        *player.get<ESM::NPC>()->mBase, *stats, content.get<ESM::GameSetting>(),
                        [&](const ESM::RefId& from, const ESM::RefId& to) {
                            // Faction-reaction result writes remain closed in this policy.
                            const auto& reactions = content.get<ESM::Faction>().find(from)->mReactions;
                            const auto found = reactions.find(to);
                            return found == reactions.end() ? 0 : found->second;
                        });
                }
            }
            const bool fullPlayerContext = stockDialogue || (mStockDialogue && clothingModifier.has_value());
            MWDialogue::Filter::Scoped scoped{ script, dialogue, disposition, cellName,
                actorScript.empty() ? result.script : actorScript, clothingModifier,
                npcStats ? &*npcStats : nullptr, weatherScriptId, playerDetected, fullPlayerContext,
                speakerAi.shouldAttack };
            MWDialogue::Filter filter(actor, choice, talkedToPlayer, scoped);
            MWDialogue::Filter::Response response{};
            if (greeting)
            {
                for (const auto& candidate : found->dialogues)
                    if (candidate.mType == ESM::Dialogue::Greeting)
                    {
                        response = filter.search(candidate, false);
                        if (response.second) { record = &candidate; break; }
                    }
            }
            else response = filter.search(*record, false);
            require(response.second != nullptr);
            require(!townGuest || response.second->mActor.empty() || response.second->mActor == actor.getCellRef().getRefId());
            const auto program = std::ranges::find_if(mResults[index], [&](const auto& value) {
                return value.topic == topic && value.info == response.second->mId; });
            require(stockDialogue || program != mResults[index].end());
            // Catalogue admission owns content and bounds, not every operation
            // mentioned by unrelated INFOs. Compile the selected unchanged result
            // against the same scoped interpreter before mutating any state.
            const auto selectedProgram = stockDialogue
                ? found->script->compileResult(response.second->mResultScript, false, {}, false, false, false, true)
                : Interpreter::Program{};
            // Stock dialogue expands the response before executing its result block.
            // Keep the private text local until every staged result succeeds.
            const auto text = Interpreter::fixDefinesDialog(response.second->mResponse, script, 4096);
            const auto actorBank = std::ranges::find_if(bank.instances, [&](const auto& instance) {
                return instance.mLocals.getScriptId() == actorScript;
            });
            bank.allowStockStartScript = stockDialogue;
            auto invocation = found->script->executeResult(state.runtime, runningExecution, content, runningResolver,
                bank, actorBank != bank.instances.end() ? *actorBank : bank.instances.front(), dialogue,
                stockDialogue ? selectedProgram : program->program, result.trace, npcStats ? &*npcStats : nullptr,
                activeReferenceState, readOnlyGlobals);
            bank.allowStockStartScript = false;
            if (stockDialogue || found->activatorSource || found->containerActivation || !found->initialTopics.empty())
            {
                int discoveryDisposition = disposition;
                if (npcStats && stats && actor.getType() == ESM::NPC::sRecordId
                    && npcStats->getBaseDisposition() != priorDisposition)
                {
                    const auto player = script.resolveReference(ESM::RefId::stringRefId("player"));
                    if (player.hasLiveReference() && player.getType() == ESM::NPC::sRecordId)
                        discoveryDisposition = MWMechanics::derivedDisposition(*actor.get<ESM::NPC>()->mBase, *npcStats,
                            *player.get<ESM::NPC>()->mBase, *stats, content.get<ESM::GameSetting>(),
                            [&](const ESM::RefId& from, const ESM::RefId& to) {
                                const auto& reactions = content.get<ESM::Faction>().find(from)->mReactions;
                                const auto foundReaction = reactions.find(to);
                                return foundReaction == reactions.end() ? 0 : foundReaction->second;
                            });
                }
                MWDialogue::Filter::Scoped discoveryScoped = scoped;
                discoveryScoped.disposition = discoveryDisposition;
                MWDialogue::Filter discoveryFilter(actor, -1, talkedToPlayer, discoveryScoped);
                MWDialogue::KeywordSearch keywords;
                for (const auto& candidate : found->dialogues)
                    if (candidate.mType == ESM::Dialogue::Topic)
                        keywords.seed(candidate.mStringId, candidate.mId.getRefIdString());
                std::vector<MWDialogue::KeywordSearch::Match> matches;
                keywords.highlightKeywords(text.begin(), text.end(), matches);
                for (const auto& match : matches)
                {
                    const auto id = ESM::RefId::stringRefId(match.mTopicId);
                    if (state.dialogue.topics.size() >= MWScript::DialogueState::MaximumRecords) break;
                    const auto& candidate = dialogue.record(id, ESM::Dialogue::Topic);
                    // Discovery is read-only. Unavailable filters never open a
                    // topic whose context the authority cannot evaluate.
                    try { if (discoveryFilter.search(candidate, false).second) dialogue.addTopic(id); }
                    catch (const std::invalid_argument&) {}
                }
            }
            if (scene.goodbyeCalled)
            {
                require(dialogue.choices.empty());
                const bool sameQuests = std::ranges::equal(state.dialogue.quests, current.dialogue.quests,
                    [](const ESM::QuestState& x, const ESM::QuestState& y) {
                        return x.mTopic == y.mTopic && x.mState == y.mState && x.mFinished == y.mFinished;
                    });
                const bool progressed = !sameQuests
                    || state.dialogue.topics != current.dialogue.topics
                    || invocation.state.globals != current.runtime.runtime.globals
                    || (npcStats && npcStats->getBaseDisposition() != priorDisposition)
                    || std::ranges::any_of(dialogue.npcDispositions, [](const auto& d) { return d.modified; })
                    || scene.removed || scene.relocated || scene.activityChanged || scene.aiSettingChanged
                    || !prepared.itemTransfers.empty();
                require(progressed);
            }
            if (scene.removed || scene.relocation)
            {
                if (scene.removed || !activeRelocatedScope || scene.relocated || scene.activityChanged)
                    require(dialogue.choices.empty()); // A removed/relocating speaker cannot own a pending choice.
                require(reservationAllows(before, execution.sourceLife, execution.character, execution.sourceReference));
                if (state.reservedLife && execution.sourceLife >= state.reservedLife)
                {
                    state.reservedLife = 0;
                    state.reservationTick = 0;
                }
                state.encounterLife = execution.sourceLife;
                if (scene.removed)
                {
                    state.relocation.reset();
                    state.activity.reset();
                }
                else
                {
                    state.relocation = scene.relocation;
                    state.activity = std::move(scene.activity);
                }
            }
            if (scene.removed || scene.relocation || (npcStats && (ownedNpc != state.npcs.end() || npcStats->getBaseDisposition() != priorDisposition)))
            {
                const Instance::Npc changed{execution.sourceReference, execution.sourceLife,
                    actor.getCellRef().getRefId(), npcStats ? npcStats->getBaseDisposition() : actor.get<ESM::NPC>()->mBase->mNpdt.mDisposition};
                if (ownedNpc != state.npcs.end()) *ownedNpc = changed;
                else
                {
                    require(state.npcs.size() < MaximumNpcsPerStory);
                    state.npcs.push_back(changed);
                }
            }
            for (const auto& foreign : dialogue.npcDispositions)
            {
                if (!foreign.modified) continue;
                const auto existing = std::ranges::find(state.npcs, foreign.record, &Instance::Npc::record);
                if (existing != state.npcs.end())
                    existing->disposition = foreign.disposition;
                else
                {
                    require(state.npcs.size() < MaximumNpcsPerStory);
                    state.npcs.push_back({0, 0, foreign.record, foreign.disposition});
                }
            }
            if (stockReferenceState.goodbyeCalled)
                require(dialogue.choices.empty());
            state.runtime.runtime.globals = std::move(invocation.state.globals);
            state.choices = std::move(dialogue.choices);
            prepared.response = text;
            prepared.goodbye = scene.goodbyeCalled || stockReferenceState.goodbyeCalled;
            result.presentation = std::move(invocation.presentation);
            ++state.runtime.tick;
            bank.write(state);
            if (stockDialogue)
            {
                require(state.dialogue.entries == current.dialogue.entries
                    && std::ranges::equal(state.dialogue.quests, current.dialogue.quests,
                        [](const auto& a, const auto& b) {
                            return a.mTopic == b.mTopic && a.mState == b.mState && a.mFinished == b.mFinished;
                        })
                    && state.runtime.runtime.globals == current.runtime.runtime.globals
                    && state.runtime.runtime.script.mLocals.mVariables == current.runtime.runtime.script.mLocals.mVariables
                    && state.runtime.runtime.script.mRunning == current.runtime.runtime.script.mRunning);
            }
            state.last = runningExecution; state.eventCursor = execution.causalEvent;
            if (state.encounterLife)
                state.last.physicalScope = (state.party.sharedScope && !state.encounterReturned)
                    ? state.party.sharedScope
                    : index + 2;
            state.lastTopic = record->mId; state.lastInfo = response.second->mId; state.lastChoice = choice;
            if (sealImage)
                prepared.image = encode(prepared.state);
            prepared.invocations = 1;
            result.outcome = SharedWorldScript::Outcome::Committed; result.executed = true;
        }
        catch (const EncounterPreparationRequired&)
        {
            // Neither locals, globals, progression nor output from discovery survives.
            // Admission already bound the sole cell/source; prepare a terminal private
            // reference and retry the identical causal occurrence from committed state.
            if (budget < 2)
            {
                prepared.state.clear(); prepared.image.clear(); prepared.response.clear(); result.presentation.clear();
                prepared.itemTransfers.clear(); prepared.worldAiMutations.clear();
                result.outcome = SharedWorldScript::Outcome::Rejected; result.executed = false;
                result.diagnostic = "Encounter discovery/retry exceeds invocation budget";
                return prepared;
            }
            auto retry = prepareDialogueImpl(before, execution, topic, choice, disposition, talkedToPlayer, cellName,
                content, resolver, budget - 1, playerStats, customClassName, speakerStats, journalStamp, true,
                playerInventory, clothingModifier, readOnlyGlobals, sealImage, foreignTargets, deathCounts,
                weatherScriptId, playerDetected, speakerAi);
            retry.result.trace.executed += result.trace.executed;
            if (retry.result.executed) ++retry.invocations;
            return retry;
        }
        catch (const MWScript::ScriptContextUnavailable& error)
        {
            prepared.state.clear(); prepared.image.clear(); prepared.invocations = 0;
            prepared.response.clear(); result.presentation.clear(); prepared.itemTransfers.clear();
            prepared.worldAiMutations.clear(); result.executed = false;
            result.outcome = SharedWorldScript::Outcome::Deferred; result.diagnostic = error.what();
        }
        catch (const std::exception& error)
        {
            prepared.state.clear(); prepared.image.clear(); prepared.invocations = 0;
            prepared.response.clear(); result.presentation.clear(); prepared.itemTransfers.clear();
            prepared.worldAiMutations.clear();
            result.outcome = SharedWorldScript::Outcome::Rejected; result.executed = false;
            result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::prepareIntent(const State& before, uint64_t character, uint64_t command,
        const DialogueIntent& request, std::string_view cellName, const MWWorld::ESMStore& content,
        const MWScript::ReferenceResolver& resolver, size_t budget, const MWMechanics::NpcStats* playerStats,
        std::optional<std::string_view> customClassName, const MWMechanics::NpcStats* speakerStats,
        std::optional<MWScript::DialogueState::Stamp> journalStamp,
        std::optional<std::span<const ItemBalance>> playerInventory,
        std::span<const ParticipantContext> partyParticipants, std::optional<int> clothingModifier,
        std::span<const ESM::Global> readOnlyGlobals, std::span<const ForeignTarget> foreignTargets,
        std::span<const DeathCount> deathCounts, std::optional<int> weatherScriptId, bool playerDetected,
        const SpeakerAiContext& speakerAi) const
    {
        Prepared rejected;
        try
        {
            require(character && command && validDialogueIntent(request));
            (void)encode(before);
            const auto found = std::ranges::find_if(before, [&](const auto& state) {
                return state.last.character == character && state.last.story == request.story;
            });
            require(found != before.end());
            const size_t callerIdx = size_t(found - before.begin());
            // Command IDs restart with a client process. The observed durable
            // revision distinguishes a new occurrence from an old receipt retry.
            if (command == found->dialogueCommand && request.revision != found->dialogueRevision)
            {
                require(request == found->dialogueRequest);
                rejected.result.outcome = SharedWorldScript::Outcome::Committed;
                return rejected;
            }
            require(request.revision == found->dialogueRevision && found->last.invocation != UINT64_MAX
                && found->eventCursor != UINT64_MAX);
            if (request.choice >= 0)
                require(request.speaker == found->dialogueRequest.speaker && request.life == found->dialogueRequest.life
                    && Misc::StringUtils::ciEqual(request.topic, found->dialogueRequest.topic)
                    && std::ranges::any_of(
                        found->choices, [&](const auto& choice) { return choice.id == request.choice; }));
            else
            {
                require(found->choices.empty() || request.speaker != found->dialogueRequest.speaker
                    || request.life != found->dialogueRequest.life);
                require((mDefinitions[callerIdx].stockDialogue && request.topic == StockDialogueGreeting)
                    || std::ranges::find(found->dialogue.topics, ESM::RefId::stringRefId(request.topic))
                        != found->dialogue.topics.end());
            }
            State effectiveBefore = before;
            bool dissented = false;
            if (found->party.partyId)
            {
                require(!found->party.suspended && !found->party.helper);
                if (found->party.controller != character)
                {
                    // Dissenting choice on an active party conversation splits the
                    // dissenter safely before commitment.
                    require(found->party.controller != 0 && request.choice >= 0 && !found->choices.empty());
                    const uint64_t oldPartyId = found->party.partyId;
                    const uint64_t nextPartyRev = found->party.partyRevision + 1;
                    const uint64_t nextCtrlRev = found->party.controllerRevision + 1;
                    auto& selfParty = effectiveBefore[callerIdx].party;
                    selfParty.partyId = 0;
                    selfParty.partyRevision = nextPartyRev;
                    selfParty.controller = 0;
                    selfParty.controllerRevision = nextCtrlRev;
                    selfParty.helper = false;
                    selfParty.suspended = false;
                    selfParty.separated = true;
                    selfParty.sharedScope = 0;
                    for (size_t i = 0; i < effectiveBefore.size(); ++i)
                        if (i != callerIdx && effectiveBefore[i].last.story == request.story
                            && effectiveBefore[i].party.partyId == oldPartyId)
                            effectiveBefore[i].party.partyRevision = nextPartyRev;
                    dissented = true;
                }
            }
            const auto& callerBefore = effectiveBefore[callerIdx];
            auto execution = callerBefore.last;
            ++execution.invocation;
            execution.causalEvent = callerBefore.eventCursor + 1;
            execution.sourceReference = request.speaker;
            execution.sourceLife = request.life;
            const bool talked
                = std::ranges::find(callerBefore.talkedSpeakers, request.speaker) != callerBefore.talkedSpeakers.end();
            const ESM::RefId topicId = ESM::RefId::stringRefId(request.topic);
            auto prepared = prepareDialogueImpl(effectiveBefore, execution, topicId, request.choice,
                0, talked, cellName, content, resolver, budget, playerStats, customClassName, speakerStats, journalStamp,
                false, playerInventory, clothingModifier, readOnlyGlobals, false, foreignTargets, deathCounts,
                weatherScriptId, playerDetected, speakerAi);
            if (prepared.result.outcome != SharedWorldScript::Outcome::Committed || !prepared.result.executed)
                return prepared;
            auto& state = prepared.state[callerIdx];
            state.dialogueRevision = request.revision + 1;
            state.dialogueCommand = command;
            state.dialogueRequest = request;
            if (!talked)
            {
                require(state.talkedSpeakers.size() < 64);
                state.talkedSpeakers.push_back(request.speaker);
            }
            if (mDefinitions[callerIdx].encounter)
            {
                state.party.encounterReference = mDefinitions[callerIdx].encounter->reference;
                state.party.encounterLife = request.life;
            }
            recordRewardReceipts(state, prepared.itemTransfers, state.last.invocation, state.party.partyId, 1,
                request.speaker, topicId, state.lastInfo);
            if (!dissented && callerBefore.party.partyId)
            {
                const uint64_t partyId = callerBefore.party.partyId;
                uint64_t partyRev = callerBefore.party.partyRevision;
                const uint64_t ctrlId = callerBefore.party.controller;
                const uint64_t ctrlRev = callerBefore.party.controllerRevision;
                std::vector<size_t> eligibleIndices;
                std::vector<size_t> helperIndices;
                std::vector<uint64_t> frozenParticipants;
                for (size_t i = 0; i < effectiveBefore.size(); ++i)
                {
                    const auto& member = effectiveBefore[i];
                    if (member.last.story != request.story || member.party.partyId != partyId || member.party.suspended)
                        continue;
                    frozenParticipants.push_back(member.last.character);
                    if (member.party.helper)
                        helperIndices.push_back(i);
                    else if (i != callerIdx)
                        eligibleIndices.push_back(i);
                }
                bool anySplit = false;
                for (const size_t pIdx : eligibleIndices)
                {
                    require(prepared.invocations < budget);
                    const uint64_t pChar = mDefinitions[pIdx].character;
                    const auto ctxIt = std::ranges::find(partyParticipants, pChar, &ParticipantContext::character);
                    const MWMechanics::NpcStats* pStats
                        = ctxIt != partyParticipants.end() && ctxIt->playerStats ? ctxIt->playerStats : playerStats;
                    const std::optional<std::string_view> pCustomClass
                        = ctxIt != partyParticipants.end() && ctxIt->customClassName ? ctxIt->customClassName
                                                                                     : customClassName;
                    std::optional<std::span<const ItemBalance>> pInv;
                    if (ctxIt != partyParticipants.end() && ctxIt->playerInventory)
                        pInv = ctxIt->playerInventory;
                    else if (!prepared.state[pIdx].playerItems.empty())
                        pInv = std::span<const ItemBalance>(prepared.state[pIdx].playerItems);
                    prepared.state[pIdx].npcItems = effectiveBefore[callerIdx].npcItems;
                    auto pExec = prepared.state[pIdx].last;
                    ++pExec.invocation;
                    pExec.causalEvent = prepared.state[pIdx].eventCursor + 1;
                    pExec.sourceReference = request.speaker;
                    pExec.sourceLife = request.life;
                    struct MemberResolver final : MWScript::ReferenceResolver
                    {
                        const MWScript::ReferenceResolver& upstream;
                        MWScript::ExecutionContext controllerExec;
                        MWScript::ExecutionContext memberExec;
                        MWWorld::Ptr memberPlayer;
                        MemberResolver(const MWScript::ReferenceResolver& u, const MWScript::ExecutionContext& c,
                            const MWScript::ExecutionContext& m, MWWorld::Ptr p)
                            : upstream(u)
                            , controllerExec(c)
                            , memberExec(m)
                            , memberPlayer(p)
                        {
                        }
                        MWWorld::Ptr resolve(const MWScript::ExecutionContext& exec, const ESM::RefId& id,
                            bool activeOnly) const override
                        {
                            require(exec == memberExec);
                            if (id == "player" && !memberPlayer.isEmpty())
                                return memberPlayer;
                            return upstream.resolve(controllerExec, id, activeOnly);
                        }
                    } memberResolver(resolver, execution, pExec,
                        ctxIt != partyParticipants.end() ? ctxIt->playerPtr : MWWorld::Ptr{});
                    const bool pTalked = std::ranges::find(prepared.state[pIdx].talkedSpeakers, request.speaker)
                        != prepared.state[pIdx].talkedSpeakers.end();
                    const auto pClothing = ctxIt != partyParticipants.end() ? ctxIt->clothingModifier : std::optional<int>{};
                    auto pPrepared = prepareDialogueImpl(prepared.state, pExec, topicId, request.choice, 0, pTalked,
                        cellName, content, memberResolver, budget - prepared.invocations, pStats, pCustomClass,
                        speakerStats, journalStamp, false, pInv, pClothing, readOnlyGlobals, false, foreignTargets, deathCounts,
                        weatherScriptId, playerDetected);
                    if (pPrepared.result.outcome != SharedWorldScript::Outcome::Committed || !pPrepared.result.executed)
                        return pPrepared;
                    prepared.peerOutputs.push_back({pChar, std::move(pPrepared.response),
                        std::move(pPrepared.result.presentation), pPrepared.goodbye});
                    auto& pState = pPrepared.state[pIdx];
                    const auto& cState = prepared.state[callerIdx];
                    pState.dialogueRevision = prepared.state[pIdx].dialogueRevision + 1;
                    pState.dialogueCommand = command;
                    pState.dialogueRequest = {request.story, request.speaker, request.life,
                        prepared.state[pIdx].dialogueRevision, request.topic, request.choice};
                    if (!pTalked)
                    {
                        require(pState.talkedSpeakers.size() < 64);
                        pState.talkedSpeakers.push_back(request.speaker);
                    }
                    if (mDefinitions[pIdx].encounter)
                    {
                        pState.party.encounterReference = mDefinitions[pIdx].encounter->reference;
                        pState.party.encounterLife = request.life;
                    }
                    recordRewardReceipts(pState, pPrepared.itemTransfers, pState.last.invocation, partyId, 1,
                        request.speaker, topicId, pState.lastInfo);
                    for (const auto& t : pPrepared.itemTransfers)
                        if (t.receipt.playerTarget)
                            prepared.itemTransfers.push_back(t);
                    const bool samePhysical = (pState.encounterLife == cState.encounterLife)
                        && (pState.relocation == cState.relocation)
                        && (bool(pState.activity) == bool(cState.activity))
                        && (!pState.activity
                            || (pState.activity->escort == cState.activity->escort
                                && pState.activity->effectivePackageType() == cState.activity->effectivePackageType()
                                && pState.activity->destination == cState.activity->destination
                                && pState.activity->destinationCell == cState.activity->destinationCell
                                && pState.activity->wander == cState.activity->wander));
                    if (!samePhysical)
                    {
                        // Incompatible physical writes split safely before commitment.
                        pState.party.partyId = 0;
                        pState.party.partyRevision = partyRev + 1;
                        pState.party.controller = 0;
                        pState.party.controllerRevision = ctrlRev + 1;
                        pState.party.helper = false;
                        pState.party.suspended = false;
                        pState.party.separated = true;
                        pState.party.sharedScope = 0;
                        pState.party.stepPartyId = partyId;
                        pState.party.stepPartyRevision = partyRev;
                        pState.party.stepController = ctrlId;
                        pState.party.stepControllerRevision = ctrlRev;
                        pState.party.stepParticipants = frozenParticipants;
                        pState.last.physicalScope = (pState.encounterLife && !pState.encounterReturned) ? pIdx + 2 : 1;
                        anySplit = true;
                    }
                    else
                    {
                        pState.npcItems = cState.npcItems;
                    }
                    prepared.state[pIdx] = std::move(pState);
                    prepared.invocations += pPrepared.invocations;
                }
                if (anySplit) ++partyRev;
                const uint64_t sharedScope = ownsSharedScope(prepared.state[callerIdx], mStockDialogue)
                    ? callerIdx + 2
                    : 0;
                for (size_t i = 0; i < prepared.state.size(); ++i)
                {
                    auto& s = prepared.state[i];
                    if (s.last.story != request.story || s.party.partyId != partyId) continue;
                    s.party.partyRevision = partyRev;
                    s.party.sharedScope = sharedScope;
                    if (mDefinitions[i].encounter)
                    {
                        s.party.encounterReference = mDefinitions[i].encounter->reference;
                        s.party.encounterLife = request.life;
                    }
                    if (!s.party.suspended)
                    {
                        s.party.stepPartyId = partyId;
                        s.party.stepPartyRevision = partyRev;
                        s.party.stepController = ctrlId;
                        s.party.stepControllerRevision = ctrlRev;
                        s.party.stepParticipants = frozenParticipants;
                        if (!s.party.helper && s.encounterLife && !s.encounterReturned && sharedScope)
                            s.last.physicalScope = sharedScope;
                    }
                }
            }
            auto output = view(prepared.state[callerIdx], *SessionId::fromValue(1), SessionGeneration::initial(),
                ServerTick::initial(), CanonicalRevision::initial());
            output.response = prepared.response; output.messages = prepared.result.presentation; output.goodbye = prepared.goodbye;
            require(!encodeReliablePersonalDialogue(output).empty());
            prepared.image = encode(prepared.state);
            return prepared;
        }
        catch (const std::exception& error)
        {
            rejected.result.diagnostic
                = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
            return rejected;
        }
    }

    std::vector<DialogueAvailableTopic> PersonalScripts::computeSpeakerTopics(const State& state, uint64_t character,
        uint64_t speakerReference, uint64_t speakerLife, MWWorld::Ptr speakerPtr, MWWorld::Ptr playerPtr,
        std::string_view cellName, const MWWorld::ESMStore& content, const MWMechanics::NpcStats* playerStats,
        std::optional<std::string_view> customClassName, const MWMechanics::NpcStats* speakerStats,
        std::optional<std::span<const ItemBalance>> playerInventory, std::optional<int> clothingModifier,
        std::span<const ESM::Global> calendarGlobals, std::span<const ESM::Global> stockReadOnlyGlobals,
        std::span<const DeathCount> deathCounts, std::optional<int> weatherScriptId, bool playerDetected,
        const SpeakerAiContext& speakerAi) const
    {
        std::vector<DialogueAvailableTopic> topics;
        if (!mDialogues || !character || !speakerReference || !speakerLife || state.size() != mDefinitions.size()
            || !speakerPtr.hasLiveReference() || speakerPtr.getType() != ESM::NPC::sRecordId
            || cellName.size() > 256)
            return topics;

        const ESM::RefId speakerRecord = speakerPtr.getCellRef().getRefId();
        const ESM::RefId actorScript = speakerPtr.getClass().getScript(speakerPtr);
        const uint64_t activeScope = mStockDialogue
            ? activeRelocationScope(state, character)
            : physicalScope(state, character);

        std::vector<ESM::RefId> stockKnownTopics;
        if (mStockDialogue)
        {
            for (size_t i = 0; i < mDefinitions.size(); ++i)
                if (mDefinitions[i].character == character && mDefinitions[i].stockDialogue)
                {
                    stockKnownTopics = state[i].dialogue.topics;
                    break;
                }
        }

        struct Winner
        {
            std::string displayName;
            uint64_t story = 0;
            uint8_t flags = 0;
            size_t infoRank = SIZE_MAX;
            bool isStock = true;
            bool isOwner = false;
        };
        std::map<std::string, Winner> winners;

        for (size_t sIdx = 0; sIdx < mDefinitions.size(); ++sIdx)
        {
            const auto& def = mDefinitions[sIdx];
            const auto& inst = state[sIdx];
            if (def.character != character || inst.dialogue.topics.empty() || inst.sourceWait)
                continue;
            const bool stockDialogue = def.stockDialogue;
            const bool encounters = def.encounter && !def.containerActivation && !def.activatorSource
                && speakerReference == def.encounter->reference;
            const bool townGuest = def.encounter && !encounters
                && (mStockDialogue || def.containerActivation || def.activatorSource);
            if (def.encounter && !encounters && !townGuest)
                continue;
            if (encounters && speakerRecord != def.encounter->record)
                continue;
            if (townGuest && speakerRecord == def.encounter->record)
                continue;
            const bool activeRelocatedScope = inst.encounterLife && inst.relocation && !inst.encounterReturned;
            if (inst.encounterLife && (!activeRelocatedScope || speakerLife != inst.encounterLife))
                continue;
            const uint64_t expectedScope = activeRelocatedScope
                ? (inst.party.sharedScope ? inst.party.sharedScope : sIdx + 2)
                : 1;
            if (activeScope != expectedScope)
                continue;
            if (inst.party.partyId
                && (inst.party.suspended || inst.party.helper || inst.party.controller != character))
                continue;
            if (inst.last.invocation == UINT64_MAX || inst.eventCursor == UINT64_MAX)
                continue;

            try
            {
                auto instCopy = inst;
                auto execution = instCopy.last;
                ++execution.invocation;
                execution.causalEvent = instCopy.eventCursor + 1;
                execution.sourceReference = speakerReference;
                execution.sourceLife = speakerLife;
                execution.physicalScope = expectedScope;
                execution.validate();

                Bank bank(execution, def, instCopy);
                const bool scriptAdmitted = actorScript.empty()
                    || ((stockDialogue || townGuest) && content.get<ESM::Script>().search(actorScript) != nullptr)
                    || std::ranges::any_of(bank.instances, [&](const auto& member) {
                           return member.mLocals.getScriptId() == actorScript;
                       });
                if (!scriptAdmitted)
                    continue;

                struct TopicResolver final : MWScript::ReferenceResolver
                {
                    MWScript::ExecutionContext expected;
                    MWWorld::Ptr speaker, player;
                    MWWorld::Ptr resolve(const MWScript::ExecutionContext& exec, const ESM::RefId& id, bool) const override
                    {
                        require(exec == expected);
                        if (id == ESM::RefId::stringRefId("player"))
                            return player;
                        if (id.empty() || id == speaker.getCellRef().getRefId())
                            return speaker;
                        throw std::invalid_argument("Unadmitted speaker topic reference");
                    }
                } topicResolver;
                topicResolver.expected = execution;
                topicResolver.speaker = speakerPtr;
                topicResolver.player = playerPtr;

                struct TopicReferenceState final : MWScript::ReferenceState
                {
                    MWScript::ExecutionContext expected;
                    MWWorld::Ptr player;
                    std::string_view playerCellName;
                    std::optional<std::span<const ItemBalance>> playerItems;
                    const std::vector<ItemBalance>* fallbackPlayerItems = nullptr;
                    std::span<const DeathCount> deaths;
                    const std::optional<Instance::Activity>* activity = nullptr;
                    void enable(const MWScript::ExecutionContext&, const MWWorld::Ptr&) override
                    { throw std::invalid_argument("Read-only topic evaluation"); }
                    void disable(const MWScript::ExecutionContext&, const MWWorld::Ptr&) override
                    { throw std::invalid_argument("Read-only topic evaluation"); }
                    bool disabled(const MWScript::ExecutionContext& exec, const MWWorld::Ptr&) const override
                    { require(exec == expected); return false; }
                    int deathCount(const MWScript::ExecutionContext& exec, const ESM::RefId& actorId) const override
                    {
                        require(exec == expected && actorId.is<ESM::StringRefId>() && !actorId.empty());
                        const auto foundDeath = std::ranges::find(deaths, actorId, &DeathCount::record);
                        return foundDeath == deaths.end() ? 0 : foundDeath->count;
                    }
                    int itemCount(const MWScript::ExecutionContext& exec, const MWWorld::Ptr& ptr,
                        const ESM::RefId& item) const override
                    {
                        require(exec == expected);
                        if (ptr != player)
                            return 0;
                        if (playerItems)
                        {
                            const auto it = std::ranges::find(*playerItems, item, &ItemBalance::item);
                            return it == playerItems->end() ? 0 : it->count;
                        }
                        if (fallbackPlayerItems)
                        {
                            const auto it = std::ranges::find(*fallbackPlayerItems, item, &ItemBalance::item);
                            return it == fallbackPlayerItems->end() ? 0 : it->count;
                        }
                        return 0;
                    }
                    bool pcCell(const MWScript::ExecutionContext& exec, std::string_view name) const override
                    {
                        require(exec == expected && !name.empty());
                        return !playerCellName.empty()
                            && Misc::StringUtils::ciCompareLen(name, playerCellName, name.length()) == 0;
                    }
                    bool aiPackageDone(const MWScript::ExecutionContext& exec, const MWWorld::Ptr&) const override
                    { require(exec == expected); return activity && *activity && (*activity)->completed; }
                    int currentAiPackage(const MWScript::ExecutionContext& exec, const MWWorld::Ptr&) const override
                    { require(exec == expected); return activity && *activity ? (*activity)->effectivePackageType() : -1; }
                } refState;
                refState.expected = execution;
                refState.player = playerPtr;
                refState.playerCellName = cellName;
                refState.playerItems = playerInventory;
                refState.fallbackPlayerItems = &instCopy.playerItems;
                refState.deaths = deathCounts;
                refState.activity = &instCopy.activity;

                std::vector<ESM::QuestState> extraQuests;
                for (const auto& other : state)
                    if (other.last.character == character && other.last.story != def.story)
                        for (const auto& q : other.dialogue.quests)
                            if (std::ranges::none_of(def.dialogues, [&](const auto& d) {
                                    return d.mType == ESM::Dialogue::Journal && d.mId == q.mTopic;
                                })
                                && std::ranges::find(extraQuests, q.mTopic, &ESM::QuestState::mTopic) == extraQuests.end())
                                extraQuests.push_back(q);

                MWScript::DialogueState dialogue(execution, instCopy.dialogue, def.dialogues, true, stockDialogue);
                dialogue.setExtraQuests(extraQuests);

                std::optional<MWMechanics::NpcStats> statsCopy;
                if (playerStats) statsCopy.emplace(*playerStats);
                FilterContext script(execution, content, topicResolver, bank, dialogue, instCopy.runtime.runtime.globals,
                    statsCopy ? &*statsCopy : nullptr, cellName, customClassName, &refState);
                script.readOnlyGlobals = stockDialogue ? stockReadOnlyGlobals : calendarGlobals;
                if (stockDialogue || townGuest)
                {
                    script.peerStories = state;
                    script.peerCharacter = character;
                }

                std::optional<MWMechanics::NpcStats> npcStats;
                int disposition = 0;
                if (speakerStats)
                {
                    npcStats.emplace(*speakerStats);
                    auto ownedNpc = std::ranges::find(instCopy.npcs, speakerReference, &Instance::Npc::reference);
                    if (ownedNpc == instCopy.npcs.end())
                        ownedNpc = std::ranges::find_if(instCopy.npcs, [&](const auto& npc) {
                            return !npc.reference && npc.record == speakerRecord;
                        });
                    if (ownedNpc != instCopy.npcs.end())
                        npcStats->setBaseDisposition(ownedNpc->disposition);
                    const bool needsDisposition = std::ranges::any_of(def.dialogues, [](const auto& candidate) {
                        return candidate.mType == ESM::Dialogue::Topic
                            && std::ranges::any_of(candidate.mInfo, [](const auto& info) {
                                return info.mData.mDisposition != 0;
                            });
                    });
                    if (needsDisposition && statsCopy && playerPtr.hasLiveReference()
                        && playerPtr.getType() == ESM::NPC::sRecordId)
                    {
                        disposition = MWMechanics::derivedDisposition(*speakerPtr.get<ESM::NPC>()->mBase, *npcStats,
                            *playerPtr.get<ESM::NPC>()->mBase, *statsCopy, content.get<ESM::GameSetting>(),
                            [&](const ESM::RefId& from, const ESM::RefId& to) {
                                const auto& reactions = content.get<ESM::Faction>().find(from)->mReactions;
                                const auto foundReaction = reactions.find(to);
                                return foundReaction == reactions.end() ? 0 : foundReaction->second;
                            });
                    }
                }

                const bool talked = std::ranges::find(inst.talkedSpeakers, speakerReference) != inst.talkedSpeakers.end();
                const bool fullPlayerContext = stockDialogue || (mStockDialogue && clothingModifier.has_value());
                MWDialogue::Filter::Scoped scoped{ script, dialogue, disposition, cellName,
                    actorScript.empty() ? instCopy.runtime.runtime.script.mId : actorScript, clothingModifier,
                    npcStats ? &*npcStats : nullptr, weatherScriptId, playerDetected, fullPlayerContext,
                    speakerAi.shouldAttack };
                MWDialogue::Filter filter(speakerPtr, -1, talked, scoped);

                const bool storyStarted = !inst.dialogue.quests.empty() || inst.dialogueRevision > 0;

                for (const auto& topicId : inst.dialogue.topics)
                {
                    const auto recIt = std::ranges::find_if(def.dialogues, [&](const auto& d) {
                        return d.mType == ESM::Dialogue::Topic && d.mId == topicId;
                    });
                    if (recIt == def.dialogues.end())
                        continue;
                    MWDialogue::Filter::Response match{};
                    try
                    {
                        match = filter.search(*recIt, false);
                    }
                    catch (const std::exception&)
                    {
                        continue;
                    }
                    if (!match.second)
                        continue;
                    if (townGuest && !match.second->mActor.empty() && match.second->mActor != speakerRecord)
                        continue;
                    if (!stockDialogue)
                    {
                        const auto prog = std::ranges::find_if(mResults[sIdx], [&](const auto& value) {
                            return value.topic == topicId && value.info == match.second->mId;
                        });
                        if (prog == mResults[sIdx].end())
                            continue;
                    }
                    else if (!match.second->mResultScript.empty())
                    {
                        try
                        {
                            (void)def.script->compileResult(match.second->mResultScript, false, {}, false, false, false, true);
                        }
                        catch (const std::exception&)
                        {
                            continue;
                        }
                    }

                    const bool isActorSpecific = !match.second->mActor.empty() && match.second->mActor == speakerRecord;
                    if (mStockDialogue && !stockDialogue)
                    {
                        const bool inStockKnown = std::ranges::find(stockKnownTopics, topicId) != stockKnownTopics.end();
                        const bool isAddedTopic = !def.initialTopics.empty()
                            && std::ranges::find(def.initialTopics, topicId) == def.initialTopics.end();
                        if (!isActorSpecific && !inStockKnown && !storyStarted && !isAddedTopic)
                            continue;
                    }

                    const ESM::Dialogue* canonical = content.get<ESM::Dialogue>().search(topicId);
                    size_t infoRank = SIZE_MAX;
                    if (canonical && canonical->mType == ESM::Dialogue::Topic)
                    {
                        size_t idx = 0;
                        for (const auto& info : canonical->mInfo)
                        {
                            if (info.mId == match.second->mId)
                            {
                                infoRank = idx;
                                break;
                            }
                            ++idx;
                        }
                    }
                    std::string displayName = canonical && !canonical->mStringId.empty()
                        ? canonical->mStringId
                        : (!recIt->mStringId.empty() ? recIt->mStringId : topicId.toString());
                    if (displayName.empty() || displayName.size() > 128 || displayName.find('\0') != displayName.npos)
                        continue;

                    const std::string lower = Misc::StringUtils::lowerCase(displayName);
                    Winner candidate{ std::move(displayName), def.story, uint8_t(isActorSpecific ? 1u : 0u),
                        infoRank, stockDialogue, encounters };
                    const auto existing = winners.find(lower);
                    if (existing == winners.end()
                        || std::tuple(candidate.infoRank, candidate.isStock, !candidate.isOwner, candidate.story)
                            < std::tuple(existing->second.infoRank, existing->second.isStock, !existing->second.isOwner,
                                existing->second.story))
                        winners.insert_or_assign(lower, std::move(candidate));
                }
            }
            catch (const std::exception&)
            {
                continue;
            }
        }

        topics.reserve(std::min(winners.size(), MaximumSpeakerTopics));
        for (auto& [_, w] : winners)
            topics.push_back({ std::move(w.displayName), w.story, w.flags });
        std::ranges::sort(topics, [](const DialogueAvailableTopic& a, const DialogueAvailableTopic& b) {
            return Misc::StringUtils::ciLess(a.topic, b.topic);
        });
        if (topics.size() > MaximumSpeakerTopics)
            topics.resize(MaximumSpeakerTopics);
        return topics;
    }

    uint64_t PersonalScripts::reservationOwner(const State& state, uint64_t life, uint64_t reference)
    {
        const Instance* first = nullptr;
        for (const auto& entry : state)
            if (entry.reservedLife && entry.reservedLife <= life
                && (!reference || !entry.last.sourceReference || entry.last.sourceReference == reference)
                && (!first || std::tuple(entry.reservationTick, entry.last.character, entry.last.story)
                    < std::tuple(first->reservationTick, first->last.character, first->last.story))) first = &entry;
        return first ? first->last.character : 0;
    }

    bool PersonalScripts::reservationAllows(const State& state, uint64_t life, uint64_t character, uint64_t reference)
    {
        const uint64_t owner = reservationOwner(state, life, reference);
        if (!owner || owner == character) return true;
        for (const auto& ownerEntry : state)
            if (ownerEntry.last.character == owner && ownerEntry.reservedLife && ownerEntry.reservedLife <= life
                && (!reference || !ownerEntry.last.sourceReference || ownerEntry.last.sourceReference == reference)
                && ownerEntry.party.partyId && !ownerEntry.party.suspended)
                for (const auto& member : state)
                    if (member.last.story == ownerEntry.last.story && member.last.character == character
                        && member.party.partyId == ownerEntry.party.partyId && !member.party.suspended)
                        return true;
        return false;
    }

    PersonalScripts::Prepared PersonalScripts::prepareContainerActivation(const State& before, uint64_t character,
        uint64_t reference, const MWWorld::ESMStore& content, size_t budget, MWScript::DialogueState::Stamp stamp) const
    {
        size_t index = mDefinitions.size();
        size_t scriptIndex = 0;
        ESM::RefId actRecord;
        for (size_t i = 0; i < mDefinitions.size(); ++i)
        {
            const auto& definition = mDefinitions[i];
            if (definition.character != character || !definition.encounter) continue;
            if (definition.containerActivation && definition.encounter->reference == reference)
            {
                index = i;
                scriptIndex = 0;
                actRecord = definition.encounter->record;
                break;
            }
            const auto actIt = std::ranges::find(definition.activations, reference,
                &Definition::ScriptedActivation::reference);
            if (actIt != definition.activations.end())
            {
                index = i;
                scriptIndex = actIt->scriptIndex;
                actRecord = actIt->record;
                break;
            }
        }
        const uint64_t activeScope = mStockDialogue
            ? activeRelocationScope(before, character)
            : physicalScope(before, character);
        if (index == mDefinitions.size() || before.size() != mDefinitions.size() || !budget
            || !stamp.valid() || activeScope != 1)
            return {};
        const auto& found = mDefinitions[index];
        auto execution = before[index].last;
        if (execution.invocation == UINT64_MAX)
            return {};
        ++execution.invocation;
        execution.causalEvent = 0;
        execution.sourceReference = found.encounter->reference;
        execution.sourceLife = 1; // Immutable authored placement.
        struct Activation final : MWScript::ReferenceResolver, MWScript::ReferenceState
        {
            MWWorld::ManualRef source;
            const MWScript::ExecutionContext& expected;
            bool opened = false;
            Activation(const MWWorld::ESMStore& store, const ESM::RefId& record, const MWScript::ExecutionContext& execution)
                : source(store, record), expected(execution)
            {
                const bool isCont = source.getPtr().getType() == ESM::Container::sRecordId;
                bool isCorpse = false;
                if (source.getPtr().getType() == ESM::NPC::sRecordId)
                {
                    const auto* npc = source.getPtr().get<ESM::NPC>()->mBase;
                    isCorpse = npc->mNpdtType != ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS && npc->mNpdt.mHealth <= 0;
                }
                require(isCont || isCorpse);
                auto& data = source.getPtr().getRefData();
                (void)data.onActivate();
                require(!data.activate());
            }
            MWWorld::Ptr resolve(const MWScript::ExecutionContext& context, const ESM::RefId& id, bool) const override
            {
                require(context == expected && (id.empty() || id == source.getPtr().getCellRef().getRefId()));
                return source.getPtr();
            }
            bool onActivate(const MWScript::ExecutionContext& context, const MWWorld::Ptr& ptr) override
            {
                require(ptr == resolve(context, {}, false));
                return source.getPtr().getRefData().onActivate();
            }
            void activate(const MWScript::ExecutionContext& context, const MWWorld::Ptr& ptr) override
            {
                require(ptr == resolve(context, {}, false) && !opened && source.getPtr().getRefData().activateByScript());
                opened = true;
            }
            void enable(const MWScript::ExecutionContext&, const MWWorld::Ptr&) override { require(false); }
            void disable(const MWScript::ExecutionContext&, const MWWorld::Ptr&) override { require(false); }
            bool disabled(const MWScript::ExecutionContext&, const MWWorld::Ptr&) const override { require(false); return false; }
        } activation(content, actRecord, execution);
        std::vector<ESM::QuestState> extraQuests;
        for (const auto& other : before)
            if (other.last.character == character && other.last.story != found.story)
                for (const auto& q : other.dialogue.quests)
                    if (std::ranges::find(extraQuests, q.mTopic, &ESM::QuestState::mTopic) == extraQuests.end())
                        extraQuests.push_back(q);
        auto prepared = prepareBank(before, index, execution, content, activation, budget, &activation, stamp,
            {}, extraQuests, scriptIndex);
        if (prepared.result.executed && !activation.opened)
            return {};
        return prepared;
    }

    PersonalScripts::Prepared PersonalScripts::prepareScheduled(const State& before, uint64_t worldTick,
        std::span<const uint64_t> activeCharacters, const MWWorld::ESMStore& content,
        const MWScript::ReferenceResolver& resolver, const Source* source,
        std::span<const Source> sources) const
    {
        Prepared prepared;
        auto& result = prepared.result;
        result.invocationTick = worldTick;
        try
        {
            require(worldTick && before.size() == mDefinitions.size()
                && activeCharacters.size() <= MaximumActiveCharacters);
            for (size_t i = 0; i < activeCharacters.size(); ++i)
            {
                require(activeCharacters[i] && std::ranges::any_of(mDefinitions,
                    [&](const auto& entry) { return entry.character == activeCharacters[i]; }));
                require(std::find(activeCharacters.begin(), activeCharacters.begin() + i, activeCharacters[i])
                    == activeCharacters.begin() + i);
            }
            // Candidate instances are validated on commit/encode.
            const std::span<const Source> allSources = !sources.empty() ? sources
                : (source ? std::span<const Source>(source, 1) : std::span<const Source>{});
            const auto hasActorSource = [&](size_t defIndex) {
                return mDefinitions[defIndex].encounter && !mDefinitions[defIndex].stockDialogue
                    && !mDefinitions[defIndex].containerActivation;
            };
            const auto findSource = [&](size_t defIndex) -> const Source* {
                if (!hasActorSource(defIndex)) return nullptr;
                const auto& enc = *mDefinitions[defIndex].encounter;
                const auto it = std::ranges::find_if(allSources, [&](const Source& candidate) {
                    return candidate.reference == enc.reference && candidate.record == enc.record;
                });
                return it == allSources.end() ? nullptr : &*it;
            };
            for (size_t d = 0; d < mDefinitions.size(); ++d)
            {
                if (!hasActorSource(d)) continue;
                const auto* storySource = findSource(d);
                require(storySource && storySource->life
                    && (storySource->living ? !storySource->respawnTick : bool(storySource->respawnTick)));
                require(std::ranges::all_of(storySource->position.pos, [](float v) { return std::isfinite(v); })
                    && std::ranges::all_of(storySource->position.rot, [](float v) { return std::isfinite(v); })
                    && storySource->playerInventories.size() <= MaximumActiveCharacters);
                for (size_t p = 0; p < storySource->playerInventories.size(); ++p)
                    require(storySource->playerInventories[p].character
                        && std::ranges::none_of(std::span(storySource->playerInventories).first(p), [&](const auto& prev) {
                               return prev.character == storySource->playerInventories[p].character;
                           }));
                require(storySource->events.size() <= MaximumLifeEvents && storySource->life <= MaximumLifeEvents + 1
                    && storySource->events.size() == storySource->life - (storySource->living ? 1 : 0));
                uint64_t previousTick = 0;
                for (size_t e = 0; e < storySource->events.size(); ++e)
                {
                    const auto& event = storySource->events[e];
                    require(event.life == e + 1 && event.tick > previousTick && event.tick <= worldTick
                        && (event.killer ? event.killerLife && (event.killerKind == 1 || event.killerKind == 2)
                            : !event.killerKind && !event.killerLife && !event.owner && !event.ownerLife && !event.helper)
                        && bool(event.owner) == bool(event.ownerLife)
                        && (event.killerKind != 1 || (event.owner == event.killer && event.ownerLife == event.killerLife))
                        && (!event.helper || event.owner));
                    previousTick = event.tick;
                    require(event.killerKind != 1
                        || reservationAllows(before, event.life, event.owner, storySource->reference));
                }
                if (!storySource->living) require(storySource->events.back().killer == storySource->killer
                    && storySource->events.back().killerKind == storySource->killerKind);
            }
            struct SourceResolver final : MWScript::ReferenceResolver, MWScript::ReferenceState
            {
                const Source& source;
                const MWWorld::ESMStore& store;
                MWWorld::ManualRef reference;
                MWWorld::ManualRef playerReference;
                bool events, encounters, activities = false, npcBanks = false;
                uint64_t cursor = 0, expectedScope = 1, expectedLife = 0;
                bool privateScope = false, reservedByOther = false, removed = false, activated = false;
                bool activityChanged = false, forcedGreeting = false;
                std::array<float, 3> origin{}, currentPos{};
                float currentYaw = 0;
                std::optional<Instance::Activity> activeActivity;
                std::vector<uint64_t> partyMembers;
                std::vector<uint64_t> helperExcludedLives;
                StoryItemTransaction items;
                std::vector<Prepared::StagedItemTransfer> transfers;
                SourceResolver(const Source& value, const MWWorld::ESMStore& contentStore, bool lifeEvents,
                    bool allowEncounters, bool allowActivities = false, bool allowNpcBanks = false)
                    : source(value), store(contentStore), reference(contentStore, value.record)
                    , playerReference(contentStore,
                          contentStore.get<ESM::NPC>().search(ESM::RefId::stringRefId("player"))
                              ? ESM::RefId::stringRefId("player")
                              : value.record)
                    , events(lifeEvents), encounters(allowEncounters), activities(allowActivities), npcBanks(allowNpcBanks)
                    , expectedLife(value.life)
                {
                    reference.getPtr().getRefData().setPosition(value.position);
                }
                int deathCount(const MWScript::ExecutionContext& execution, const ESM::RefId& actorId) const override
                {
                    validateScope(execution);
                    const auto foundDeath = std::ranges::find(source.deathCounts, actorId, &DeathCount::record);
                    return foundDeath == source.deathCounts.end() ? 0 : foundDeath->count;
                }
                void setForceSneak(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, bool) override
                {
                    require(encounters && ptr == resolve(execution, source.record, false) && ptr.getType() == ESM::NPC::sRecordId);
                    validateScope(execution);
                }
                bool forceSneak(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                {
                    require(encounters && ptr == resolve(execution, source.record, false) && ptr.getType() == ESM::NPC::sRecordId);
                    validateScope(execution);
                    return false;
                }
                bool eventCredits(const LifeEvent& event, uint64_t character) const
                {
                    if (event.helper || !event.owner) return false;
                    if (std::ranges::find(helperExcludedLives, event.life) != helperExcludedLives.end())
                        return false;
                    if (event.owner == character) return true;
                    return std::ranges::find(partyMembers, event.owner) != partyMembers.end();
                }
                bool ownDeath(uint64_t character) const
                {
                    if (source.living) return false;
                    return events ? eventCredits(source.events.back(), character)
                        : source.killerKind == 1 && source.killer == character;
                }
                bool eligible(uint64_t character) const
                {
                    return std::ranges::any_of(source.events, [&](const auto& event) {
                        return event.life > cursor && eventCredits(event, character);
                    });
                }
                MWWorld::Ptr resolve(const MWScript::ExecutionContext& execution, const ESM::RefId& id, bool) const override
                {
                    require(execution.physicalScope == expectedScope && execution.sourceReference == source.reference
                        && execution.sourceLife == expectedLife
                        && (id.empty() || id == source.record || (encounters && id == "player")));
                    if (!privateScope && !source.living && !events)
                    {
                        require(source.killer && (source.killerKind == 1 || source.killerKind == 2));
                        // Own consequences remain queryable; a foreign death
                        // defers source reads. Death does not change the canonical
                        // enabled flag. Attributed OnDeath requires the event policy.
                        if (source.killerKind != 1 || source.killer != execution.character)
                            throw MWScript::ScriptSourceWait(source.reference, source.life, source.respawnTick);
                    }
                    if (id == "player")
                        return playerReference.getPtr();
                    return reference.getPtr();
                }
                const ESM::Position& position(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                {
                    require(ptr == resolve(execution, source.record, false));
                    if (!privateScope && !source.living && !ownDeath(execution.character))
                        throw MWScript::ScriptSourceWait(source.reference, source.life, source.respawnTick);
                    return reference.getPtr().getRefData().getPosition();
                }
                void enable(const MWScript::ExecutionContext&, const MWWorld::Ptr&) override
                { throw std::invalid_argument("Scheduled source writes not admitted"); }
                void disable(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
                {
                    require(encounters && ptr == resolve(execution, source.record, false)
                        && ptr.hasLiveReference() && ptr.getType() == ESM::NPC::sRecordId);
                    if (!privateScope && !source.living && !ownDeath(execution.character))
                        throw MWScript::ScriptSourceWait(source.reference, source.life, source.respawnTick);
                    require((privateScope || source.living) && !reservedByOther && !activityChanged);
                    removed = true;
                    activeActivity.reset();
                    reference.getPtr().getRefData().disable();
                }
                void aiTravel(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr,
                    const std::array<float, 3>& destination, bool repeat, const ESM::RefId& follower, float duration) override
                {
                    aiPackage(execution, ptr, follower.empty() ? 1 : 2, destination, repeat, follower, duration, {});
                }
                void aiPackage(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, int packageType,
                    const std::array<float, 3>& destination, bool repeat, const ESM::RefId& follower, float duration,
                    std::string_view cellName, std::span<const unsigned char> idle = {}) override
                {
                    require(encounters && activities && npcBanks && ptr == resolve(execution, source.record, false)
                        && ptr.hasLiveReference() && ptr.getType() == ESM::NPC::sRecordId);
                    validateScope(execution);
                    require((privateScope || source.living) && !removed && !reservedByOther);
                    require(packageType >= 0 && packageType <= 3 && std::isfinite(duration) && duration >= 0 && duration <= 720);
                    ESM::RefId destCell;
                    if (!cellName.empty())
                    {
                        require((packageType == 2 || packageType == 3)
                            && cellExists(store, cellName));
                        destCell = ESM::RefId::stringRefId(cellName);
                    }
                    if (packageType == 0)
                        require(follower.empty() && idle.size() <= 8
                            && std::ranges::all_of(destination, [](float v) { return std::isfinite(v) && v == std::trunc(v) && v >= 0; })
                            && destination[0] <= INT16_MAX && destination[1] <= 720 && destination[2] <= 23);
                    else if (!idle.empty()) require(false);
                    else if (packageType == 1)
                        require(duration == 0 && follower.empty());
                    else
                        require(follower == ESM::RefId::stringRefId("player"));
                    const std::array<float, 3> targetPos = packageType == 0 ? currentPos : destination;
                    Instance::Relocation target{origin, targetPos, 0}; target.validate(true);
                    Instance::Activity next;
                    if (activeActivity)
                    {
                        next.walkSpeed = activeActivity->walkSpeed;
                        next.tick = activeActivity->tick;
                        next.actorImage = activeActivity->actorImage;
                    }
                    next.escort = (packageType == 2 || packageType == 3);
                    next.completed = false;
                    next.destination = targetPos;
                    next.destinationTimer = 2;
                    next.followDistance = 450;
                    next.steps = 0;
                    next.packageType = (packageType == 0 || packageType == 3 || !destCell.empty()) ? packageType : -1;
                    next.destinationCell = std::move(destCell);
                    if (packageType == 0)
                    {
                        next.wander = ESM::AIWander{int16_t(destination[0]), int16_t(destination[1]),
                            uint8_t(destination[2]), {}, uint8_t(repeat)};
                        std::copy(idle.begin(), idle.end(), next.wander->mIdle);
                    }
                    activeActivity = std::move(next);
                    activityChanged = true;
                }
                bool aiPackageDone(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                {
                    require(encounters && activities && npcBanks && ptr == resolve(execution, source.record, false));
                    validateScope(execution);
                    return activeActivity && activeActivity->completed;
                }
                int currentAiPackage(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                {
                    require(encounters && activities && npcBanks && ptr == resolve(execution, source.record, false));
                    validateScope(execution);
                    return activeActivity ? activeActivity->effectivePackageType() : -1;
                }
                bool pcCell(const MWScript::ExecutionContext& execution, std::string_view name) const override
                {
                    require(encounters && npcBanks && !name.empty()
                        && name.size() <= MWScript::ExecutionContext::MaximumReferenceNameBytes
                        && name.find('\0') == std::string_view::npos);
                    validateScope(execution);
                    const auto loc = std::ranges::find(source.playerLocations, execution.character, &PlayerLocation::character);
                    if (loc == source.playerLocations.end() || loc->cellName.empty()) return false;
                    return Misc::StringUtils::ciCompareLen(name, loc->cellName, name.length()) == 0;
                }
                float distance(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& from,
                    const ESM::RefId& toId) const override
                {
                    require(encounters && npcBanks);
                    validateScope(execution);
                    const auto to = resolve(execution, toId, false);
                    const auto srcPtr = reference.getPtr();
                    const auto plrPtr = playerReference.getPtr();
                    require((from == srcPtr && to == plrPtr) || (from == plrPtr && to == srcPtr));
                    const auto& npcPos = srcPtr.getRefData().getPosition().pos;
                    std::array<float, 3> plrPos{plrPtr.getRefData().getPosition().pos[0],
                        plrPtr.getRefData().getPosition().pos[1], plrPtr.getRefData().getPosition().pos[2]};
                    const auto loc = std::ranges::find(source.playerLocations, execution.character, &PlayerLocation::character);
                    if (loc != source.playerLocations.end()) plrPos = loc->position;
                    const double dx = double(npcPos[0]) - plrPos[0], dy = double(npcPos[1]) - plrPos[1],
                                 dz = double(npcPos[2]) - plrPos[2];
                    const float dist = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
                    require(std::isfinite(dist));
                    return dist;
                }
                void forceGreeting(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
                {
                    require(encounters && npcBanks && ptr == resolve(execution, source.record, false));
                    validateScope(execution);
                    require(!disabled(execution, ptr));
                    forcedGreeting = true;
                }
                bool disabled(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) const override
                {
                    require(ptr == resolve(execution, source.record, false));
                    if (!privateScope && !source.living && !ownDeath(execution.character))
                        throw MWScript::ScriptSourceWait(source.reference, source.life, source.respawnTick);
                    return removed || !ptr.getRefData().isEnabled();
                }
                bool onActivate(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
                {
                    require(ptr == resolve(execution, source.record, false));
                    if (!privateScope && !source.living && !ownDeath(execution.character))
                        throw MWScript::ScriptSourceWait(source.reference, source.life, source.respawnTick);
                    return !disabled(execution, ptr) && reference.getPtr().getRefData().onActivate();
                }
                void activate(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
                {
                    require(ptr == resolve(execution, source.record, false));
                    if (!privateScope && !source.living && !ownDeath(execution.character))
                        throw MWScript::ScriptSourceWait(source.reference, source.life, source.respawnTick);
                    require(!activated && !disabled(execution, ptr) && reference.getPtr().getRefData().activateByScript());
                    activated = true;
                }
                bool onDeath(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr) override
                {
                    require(events && ptr == resolve(execution, source.record, false));
                    for (const auto& event : source.events)
                        if (event.life > cursor && (!privateScope || event.life < expectedLife)
                            && eventCredits(event, execution.character))
                        { cursor = event.life; return true; }
                    if (!privateScope && !source.living && !ownDeath(execution.character))
                        throw MWScript::ScriptSourceWait(source.reference, source.life, source.respawnTick);
                    return false;
                }
                float health(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, bool ratio) const override
                {
                    const auto* activeStats = privateScope && source.privateStats ? source.privateStats : source.stats;
                    require(ptr == resolve(execution, source.record, false) && activeStats);
                    const auto& health = activeStats->getHealth();
                    require(std::isfinite(health.getCurrent()) && std::isfinite(health.getModified())
                        && (privateScope ? health.getCurrent() > 0 : source.living == (health.getCurrent() > 0)));
                    if (!privateScope && !source.living && !ownDeath(execution.character))
                        throw MWScript::ScriptSourceWait(source.reference, source.life, source.respawnTick);
                    const float value = ratio ? health.getRatio(false) : health.getCurrent();
                    require(std::isfinite(value));
                    return value;
                }
                void validateScope(const MWScript::ExecutionContext& execution) const
                {
                    require(execution.physicalScope == expectedScope && execution.sourceReference == source.reference
                        && execution.sourceLife == expectedLife);
                    if (!privateScope && !source.living && !ownDeath(execution.character) && !eligible(execution.character))
                    {
                        require(events || (source.killer && (source.killerKind == 1 || source.killerKind == 2)));
                        throw MWScript::ScriptSourceWait(source.reference, source.life, source.respawnTick);
                    }
                }
                bool cellChanged(const MWScript::ExecutionContext& execution) const override
                {
                    validateScope(execution);
                    const auto player = std::ranges::find(source.playerLocations, execution.character, &PlayerLocation::character);
                    if (player != source.playerLocations.end()) return player->cellChanged;
                    return source.cellChanged && (!source.cellChangedCharacter || source.cellChangedCharacter == execution.character);
                }
                bool menuMode(const MWScript::ExecutionContext& execution) const override
                {
                    validateScope(execution);
                    return false;
                }
                bool playerSleeping(const MWScript::ExecutionContext& execution) const override
                {
                    validateScope(execution);
                    return source.sleeping && (!source.sleepingCharacter || source.sleepingCharacter == execution.character);
                }
                int itemCount(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, const ESM::RefId& item) const override
                {
                    require(encounters);
                    validateScope(execution);
                    return items.itemCount(execution, ptr, item);
                }
                void addItem(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, const ESM::RefId& item, int count) override
                {
                    require(encounters);
                    validateScope(execution);
                    items.addItem(execution, ptr, item, count);
                }
                void removeItem(const MWScript::ExecutionContext& execution, const MWWorld::Ptr& ptr, const ESM::RefId& item, int count) override
                {
                    require(encounters);
                    validateScope(execution);
                    items.removeItem(execution, ptr, item, count);
                }
            };
            for (const auto& entry : before) require(entry.scheduledTick <= worldTick);
            prepared.state = before;
            bool processed = false;
            for (size_t i = 0; i < prepared.state.size(); ++i)
            {
                auto& inst = prepared.state[i];
                if (!inst.party.partyId || !inst.party.helper || inst.party.suspended) continue;
                const auto* src = findSource(i);
                if (!src) continue;
                for (const auto& ev : src->events)
                    if (ev.owner == inst.last.character
                        && std::ranges::find(inst.party.helperLives, ev.life) == inst.party.helperLives.end())
                    {
                        require(inst.party.helperLives.size() < MaximumLifeEvents);
                        inst.party.helperLives.push_back(ev.life);
                        std::ranges::sort(inst.party.helperLives);
                        processed = true;
                    }
            }
            for (size_t i = 0; i < before.size(); ++i)
            {
                if (mDefinitions[i].stockDialogue || mDefinitions[i].containerActivation) continue;
                source = findSource(i);
                std::unique_ptr<SourceResolver> sourceResolver;
                if (source)
                    sourceResolver = std::make_unique<SourceResolver>(*source, content, true, true, true, true);
                const auto& current = prepared.state[i];
                if (current.party.suspended || current.party.helper
                        || (current.party.partyId && !current.party.controller))
                    continue;
                const auto scope = mStockDialogue
                    ? activeRelocationScope(prepared.state, current.last.character)
                    : physicalScope(prepared.state, current.last.character);
                const uint64_t expectedPrivateScope = current.party.sharedScope ? current.party.sharedScope : i + 2;
                if (current.encounterReturned
                    || (current.encounterLife ? (!current.relocation || scope != expectedPrivateScope)
                                              : scope != 1)
                    || current.scheduledTick == worldTick
                    || std::ranges::find(activeCharacters, current.last.character) == activeCharacters.end()) continue;
                require(prepared.invocations < MaximumInvocationsPerTransaction
                    && current.last.invocation != std::numeric_limits<uint64_t>::max());
                auto execution = current.last;
                ++execution.invocation; execution.causalEvent = 0; execution.sourceReference = execution.sourceLife = 0;
                if (sourceResolver)
                {
                    sourceResolver->cursor = current.deathCursor;
                    sourceResolver->privateScope = current.encounterLife != 0;
                    sourceResolver->expectedScope = sourceResolver->privateScope ? expectedPrivateScope : 1;
                    sourceResolver->expectedLife = sourceResolver->privateScope ? current.encounterLife : source->life;
                    sourceResolver->helperExcludedLives = current.party.helperLives;
                    if (current.party.partyId && !current.party.suspended)
                        for (const auto& peer : prepared.state)
                            if (peer.last.story == current.last.story && peer.party.partyId == current.party.partyId
                                && !peer.party.suspended)
                                sourceResolver->partyMembers.push_back(peer.last.character);
                    sourceResolver->reservedByOther = !reservationAllows(
                        before, sourceResolver->expectedLife, execution.character, source->reference);
                    sourceResolver->removed = false;
                    sourceResolver->activated = false;
                    sourceResolver->activityChanged = false;
                    sourceResolver->forcedGreeting = false;
                    sourceResolver->activeActivity = current.activity;
                    sourceResolver->reference.getPtr().getRefData() = MWWorld::RefData();
                    (void)sourceResolver->reference.getPtr().getRefData().onActivate();
                    if (source->activated && (!source->activatedCharacter || source->activatedCharacter == execution.character))
                        require(!sourceResolver->reference.getPtr().getRefData().activate());
                    ESM::Position pose = source->position;
                    if (sourceResolver->privateScope)
                    {
                        require(bool(current.relocation));
                        std::copy(current.relocation->position.begin(), current.relocation->position.end(), pose.pos);
                        pose.rot[2] = current.relocation->yaw;
                        sourceResolver->origin = current.relocation->origin;
                    }
                    else
                        std::copy(std::begin(source->position.pos), std::end(source->position.pos), sourceResolver->origin.begin());
                    std::copy(std::begin(pose.pos), std::end(pose.pos), sourceResolver->currentPos.begin());
                    sourceResolver->currentYaw = pose.rot[2];
                    sourceResolver->reference.getPtr().getRefData().setPosition(pose);
                    const auto inv = std::ranges::find(
                        source->playerInventories, execution.character, &PlayerInventory::character);
                    if (inv != source->playerInventories.end())
                        seedPlayerItems(content, prepared.state[i].playerItems, inv->items);
                    sourceResolver->transfers.clear();
                    sourceResolver->items = {&content, sourceResolver.get(), source->record, execution.character,
                        execution.story, source->reference, 2, sourceResolver->reference.getPtr(),
                        &prepared.state[i].playerItems, &prepared.state[i].npcItems,
                        &prepared.state[i].itemReceipts, &sourceResolver->transfers};
                    if (current.last.sourceReference == source->reference)
                        require((sourceResolver->privateScope ? current.encounterLife : source->life) >= current.last.sourceLife);
                    execution.sourceReference = source->reference;
                    execution.sourceLife = sourceResolver->expectedLife;
                    if (current.sourceWait)
                    {
                        const auto& wait = *current.sourceWait;
                        require(source->life >= wait.invocation.sourceLife);
                        const bool ownDeath = sourceResolver->ownDeath(execution.character);
                        if (!ownDeath && !sourceResolver->eligible(execution.character)
                            && (!source->living || source->life == wait.invocation.sourceLife))
                        {
                            auto& state = prepared.state[i];
                            if (!source->living)
                            {
                                state.sourceWait->invocation.sourceLife = source->life;
                                state.sourceWait->respawnTick = source->respawnTick;
                            }
                            state.scheduledTick = worldTick; processed = true;
                            ++prepared.invocations; // Bounded wake probe, no bytecode or story clock step.
                            continue;
                        }
                    }
                }
                std::vector<std::unique_ptr<MWWorld::ManualRef>> foreignRefs;
                std::vector<std::unique_ptr<ForeignTargetAdapter>> foreignAdapters;
                std::vector<std::vector<ItemBalance>> mergedForeignItems;
                struct ForeignDelegatingResolver final : MWScript::ReferenceResolver
                {
                    const MWScript::ReferenceResolver& upstream;
                    const std::vector<std::unique_ptr<ForeignTargetAdapter>>& foreign;
                    ForeignDelegatingResolver(const MWScript::ReferenceResolver& up,
                        const std::vector<std::unique_ptr<ForeignTargetAdapter>>& f) : upstream(up), foreign(f) {}
                    MWWorld::Ptr resolve(const MWScript::ExecutionContext& exec, const ESM::RefId& id, bool activeOnly) const override
                    {
                        if (!id.empty() && id != "player")
                            for (const auto& adapter : foreign)
                                if (adapter->binding.record == id)
                                    return activeOnly && adapter->isDisabled() ? MWWorld::Ptr{} : adapter->targetPtr;
                        return upstream.resolve(exec, id, activeOnly);
                    }
                };
                std::optional<ForeignDelegatingResolver> foreignResolver;
                std::optional<MWScript::ReferenceStateRouter> referenceEffects;
                if (sourceResolver)
                {
                    std::vector<MWScript::ReferenceStateRouter::Binding> targets{
                        MWScript::ReferenceStateRouter::Binding{sourceResolver->reference.getPtr(), sourceResolver.get()},
                        MWScript::ReferenceStateRouter::Binding{sourceResolver->playerReference.getPtr(), sourceResolver.get()}};
                    const auto& admittedForeign = mDefinitions[i].script->foreignTargets();
                    if (!source->foreignTargets.empty() && !admittedForeign.empty())
                    {
                        require(source->foreignTargets.size() <= MaximumForeignTargetsPerStory);
                        foreignResolver.emplace(*sourceResolver, foreignAdapters);
                        std::vector<ESM::RefId> boundIds;
                        mergedForeignItems.reserve(source->foreignTargets.size());
                        for (const auto& ft : source->foreignTargets)
                        {
                            if (!ft.reference || ft.record.empty() || ft.record == "player"
                                || ft.record == source->record
                                || std::ranges::find(admittedForeign, ft.record) == admittedForeign.end()
                                || std::ranges::find(boundIds, ft.record) != boundIds.end())
                                continue;
                            if (ft.isContainer ? !content.get<ESM::Container>().search(ft.record)
                                               : !content.get<ESM::NPC>().search(ft.record))
                                continue;
                            boundIds.push_back(ft.record);
                            auto ownedRef = std::make_unique<MWWorld::ManualRef>(content, ft.record);
                            auto ptr = ownedRef->getPtr();
                            ESM::Position fpose = ft.position;
                            const auto existing = std::ranges::find(prepared.state[i].foreignStates, ft.reference,
                                &Instance::ForeignState::reference);
                            if (existing != prepared.state[i].foreignStates.end())
                            {
                                if (existing->disabled) ptr.getRefData().disable();
                                if (existing->relocation)
                                {
                                    std::copy(existing->relocation->position.begin(), existing->relocation->position.end(), fpose.pos);
                                    fpose.rot[2] = existing->relocation->yaw;
                                }
                            }
                            ptr.getRefData().setPosition(fpose);
                            auto adapter = std::make_unique<ForeignTargetAdapter>();
                            adapter->expected = execution;
                            adapter->targetPtr = ptr;
                            adapter->resolver = &*foreignResolver;
                            adapter->content = &content;
                            adapter->binding = ft;
                            if (!ft.isContainer)
                            {
                                std::vector<ItemBalance> items(ft.initialItems.begin(), ft.initialItems.end());
                                for (size_t j = 0; j < prepared.state.size(); ++j)
                                {
                                    if (j == i || prepared.state[j].last.character != execution.character
                                        || !mDefinitions[j].encounter
                                        || mDefinitions[j].encounter->reference != ft.reference)
                                        continue;
                                    for (const auto& entry : prepared.state[j].npcItems)
                                    {
                                        auto it = std::ranges::find(items, entry.item, &ItemBalance::item);
                                        if (it != items.end()) it->count = entry.count;
                                        else if (items.size() < MaximumTrackedItemsPerStory)
                                            items.push_back(entry);
                                    }
                                }
                                mergedForeignItems.push_back(std::move(items));
                                adapter->binding.initialItems = mergedForeignItems.back();
                            }
                            adapter->staged = &prepared.state[i].foreignStates;
                            targets.push_back({ptr, adapter.get()});
                            foreignRefs.push_back(std::move(ownedRef));
                            foreignAdapters.push_back(std::move(adapter));
                        }
                    }
                    referenceEffects.emplace(execution, *sourceResolver, targets);
                }
                const MWScript::ReferenceResolver& activeResolver = foreignResolver
                    ? static_cast<const MWScript::ReferenceResolver&>(*foreignResolver)
                    : (sourceResolver ? static_cast<const MWScript::ReferenceResolver&>(*sourceResolver) : resolver);
                std::vector<ESM::QuestState> extraQuests;
                for (const auto& other : prepared.state)
                    if (other.last.character == execution.character && other.last.story != execution.story)
                        for (const auto& q : other.dialogue.quests)
                            if (std::ranges::find(extraQuests, q.mTopic, &ESM::QuestState::mTopic) == extraQuests.end())
                                extraQuests.push_back(q);
                const std::span<const ESM::Global> calGlobals = source ? source->calendarGlobals : std::span<const ESM::Global>{};
                auto invocation = prepare(prepared.state, execution, content, activeResolver,
                    MaximumInvocationsPerTransaction - prepared.invocations, referenceEffects ? &*referenceEffects : nullptr,
                    calGlobals, extraQuests);
                result = std::move(invocation.result);
                // Personal presentation remains closed; never send it as shared output.
                result.presentation.clear();
                if (sourceResolver && result.outcome == SharedWorldScript::Outcome::Deferred && result.sourceWait)
                {
                    const auto& dependency = *result.sourceWait;
                    require(dependency.reference == source->reference && dependency.life == source->life);
                    auto& state = prepared.state[i];
                    state.playerItems = current.playerItems;
                    state.npcItems = current.npcItems;
                    state.itemReceipts = current.itemReceipts;
                    const auto since = state.sourceWait ? state.sourceWait->sinceTick : worldTick;
                    state.sourceWait = Instance::SourceWait{execution, result.script, result.trace.instruction,
                        since, dependency.respawnTick};
                    if (!state.reservedLife)
                    {
                        require(source->life < MaximumLifeEvents);
                        state.reservedLife = source->life + 1; state.reservationTick = worldTick;
                    }
                    state.scheduledTick = worldTick; processed = true;
                    prepared.invocations += invocation.invocations;
                    continue;
                }
                if (result.outcome != SharedWorldScript::Outcome::Committed || !result.executed)
                {
                    result.diagnostic = "character=" + std::to_string(execution.character)
                        + " story=" + std::to_string(execution.story) + " scope=" + std::to_string(execution.physicalScope)
                        + " source="
                        + std::to_string(execution.sourceReference) + " life=" + std::to_string(execution.sourceLife)
                        + " " + result.diagnostic;
                    result.diagnostic.resize(std::min(result.diagnostic.size(), SharedWorldScript::MaximumDiagnosticBytes));
                    prepared.state.clear(); prepared.invocations = 0; prepared.itemTransfers.clear(); result.executed = false;
                    return prepared;
                }
                prepared.state.swap(invocation.state);
                prepared.state[i].scheduledTick = worldTick;
                if (sourceResolver)
                {
                    prepared.state[i].playerItems = std::move(invocation.state[i].playerItems);
                    prepared.state[i].npcItems = std::move(invocation.state[i].npcItems);
                    prepared.state[i].itemReceipts = std::move(invocation.state[i].itemReceipts);
                    prepared.state[i].foreignStates = std::move(invocation.state[i].foreignStates);
                    if (!sourceResolver->transfers.empty())
                    {
                        recordRewardReceipts(prepared.state[i], sourceResolver->transfers,
                            prepared.state[i].last.invocation, prepared.state[i].party.partyId, 2,
                            source->reference, mDefinitions[i].script->initial().runtime.script.mId, {});
                        prepared.itemTransfers.insert(prepared.itemTransfers.end(),
                            sourceResolver->transfers.begin(), sourceResolver->transfers.end());
                    }
                    prepared.state[i].deathCursor = sourceResolver->cursor;
                    if (prepared.state[i].reservedLife && prepared.state[i].deathCursor >= prepared.state[i].reservedLife)
                    { prepared.state[i].reservedLife = 0; prepared.state[i].reservationTick = 0; }
                    if (sourceResolver->removed || sourceResolver->activityChanged)
                    {
                        auto& state = prepared.state[i];
                        if (sourceResolver->removed) state.choices.clear();
                        require(reservationAllows(before, execution.sourceLife, execution.character, execution.sourceReference));
                        if (state.reservedLife && execution.sourceLife >= state.reservedLife)
                        {
                            state.reservedLife = 0;
                            state.reservationTick = 0;
                        }
                        state.encounterLife = execution.sourceLife;
                        if (sourceResolver->removed)
                        {
                            state.relocation.reset();
                            state.activity.reset();
                        }
                        else
                        {
                            if (!state.relocation)
                                state.relocation = Instance::Relocation{sourceResolver->origin,
                                    sourceResolver->currentPos, sourceResolver->currentYaw};
                            state.activity = std::move(sourceResolver->activeActivity);
                        }
                        state.last.physicalScope = state.party.sharedScope ? state.party.sharedScope : i + 2;
                        auto ownedNpc = std::ranges::find(state.npcs, execution.sourceReference, &Instance::Npc::reference);
                        if (ownedNpc == state.npcs.end())
                            ownedNpc = std::ranges::find_if(state.npcs, [&](const auto& npc) {
                                return !npc.reference && npc.record == source->record;
                            });
                        if (ownedNpc != state.npcs.end())
                        {
                            require(ownedNpc->record == source->record && ownedNpc->life <= execution.sourceLife);
                            ownedNpc->reference = execution.sourceReference;
                            ownedNpc->life = execution.sourceLife;
                        }
                        else
                        {
                            require(state.npcs.size() < MaximumNpcsPerStory);
                            const auto* npcRecord = content.get<ESM::NPC>().find(source->record);
                            state.npcs.push_back({execution.sourceReference, execution.sourceLife, source->record,
                                npcRecord->mNpdt.mDisposition});
                        }
                    }
                    require(prepared.state[i].clockTicks != UINT64_MAX);
                    ++prepared.state[i].clockTicks;
                }
                processed = true;
                prepared.invocations += invocation.invocations;
                require(prepared.invocations <= MaximumInvocationsPerTransaction);
            }
            if (processed)
            {
                for (size_t i = 0; i < prepared.state.size(); ++i)
                {
                    auto& cState = prepared.state[i];
                    if (!cState.party.partyId || cState.party.controller != cState.last.character) continue;
                    const uint64_t story = cState.last.story;
                    const uint64_t partyId = cState.party.partyId;
                    uint64_t partyRev = cState.party.partyRevision;
                    const uint64_t ctrlRev = cState.party.controllerRevision;
                    bool revisionChanged = false;
                    for (size_t j = 0; j < prepared.state.size(); ++j)
                    {
                        if (j == i) continue;
                        auto& mState = prepared.state[j];
                        if (mState.last.story != story || mState.party.partyId != partyId || mState.party.suspended
                            || mState.party.helper)
                            continue;
                        const bool samePhysical = (mState.encounterLife == cState.encounterLife)
                            && (mState.relocation == cState.relocation)
                            && (bool(mState.activity) == bool(cState.activity))
                            && (!mState.activity
                                || (mState.activity->escort == cState.activity->escort
                                    && mState.activity->effectivePackageType() == cState.activity->effectivePackageType()
                                    && mState.activity->destination == cState.activity->destination
                                    && mState.activity->destinationCell == cState.activity->destinationCell
                                    && mState.activity->wander == cState.activity->wander));
                        if (!samePhysical)
                        {
                            const bool online
                                = std::ranges::find(activeCharacters, mState.last.character) != activeCharacters.end();
                            if (!online)
                            {
                                mState.party.suspended = true;
                                revisionChanged = true;
                            }
                            else
                            {
                                mState.party.partyId = 0;
                                mState.party.partyRevision = partyRev + 1;
                                mState.party.controller = 0;
                                mState.party.controllerRevision = ctrlRev + 1;
                                mState.party.helper = false;
                                mState.party.suspended = false;
                                mState.party.separated = true;
                                mState.party.sharedScope = 0;
                                mState.last.physicalScope
                                    = (mState.encounterLife && !mState.encounterReturned) ? j + 2 : 1;
                                revisionChanged = true;
                            }
                        }
                    }
                    if (revisionChanged) ++partyRev;
                    const uint64_t sharedScope = ownsSharedScope(cState, mStockDialogue) ? i + 2 : 0;
                    for (size_t j = 0; j < prepared.state.size(); ++j)
                    {
                        auto& mState = prepared.state[j];
                        if (mState.last.story != story || mState.party.partyId != partyId) continue;
                        mState.party.partyRevision = partyRev;
                        mState.party.sharedScope = sharedScope;
                        if (!mState.party.helper && mState.encounterLife && !mState.encounterReturned && sharedScope)
                            mState.last.physicalScope = sharedScope;
                    }
                }
            }
            result.outcome = SharedWorldScript::Outcome::Committed;
            result.executed = processed;
            if (result.executed) prepared.image = encode(prepared.state);
            else prepared.state.clear();
        }
        catch (const std::exception& error)
        {
            prepared.state.clear(); prepared.image.clear(); prepared.invocations = 0; prepared.itemTransfers.clear();
            result.outcome = SharedWorldScript::Outcome::Rejected; result.executed = false; result.presentation.clear();
            result.diagnostic = std::string_view(error.what()).substr(0, SharedWorldScript::MaximumDiagnosticBytes);
        }
        return prepared;
    }
}
