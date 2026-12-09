#ifndef OPENMW_MWSCRIPT_DIALOGUESTATE_H
#define OPENMW_MWSCRIPT_DIALOGUESTATE_H

#include "executioncontext.hpp"
#include <components/esm3/loaddial.hpp>
#include <components/esm3/queststate.hpp>
#include <span>
#include <string>
#include <vector>

namespace Interpreter { class Context; }

namespace MWScript
{
    // Borrowed transaction state. No Environment, singleton journal or UI writes.
    class DialogueState
    {
    public:
        static constexpr size_t MaximumRecords = 64;
        static constexpr size_t MaximumInfos = 512;
        static constexpr size_t MaximumCatalogueRecords = 8192;
        static constexpr size_t MaximumCatalogueInfos = 8192;
        static constexpr size_t MaximumEntries = 64;
        static constexpr size_t MaximumTextBytes = 4096;
        static constexpr size_t MaximumJournalTextBytes = 16384;
        struct Stamp
        {
            int day = 0, month = 0, dayOfMonth = 0;
            bool valid() const;
            bool operator==(const Stamp&) const = default;
        };
        struct Entry
        {
            ESM::RefId topic, info;
            std::string text;
            Stamp stamp;
            bool operator==(const Entry&) const = default;
        };
        struct JournalText
        {
            Stamp stamp;
            virtual ~JournalText() = default;
            virtual std::string expand(std::string_view, Interpreter::Context&) const = 0;
        };
        struct State
        {
            std::vector<ESM::QuestState> quests;
            std::vector<Entry> entries;
            std::vector<ESM::RefId> topics;
        };
        struct Choice
        {
            std::string text;
            int id;
            bool operator==(const Choice&) const = default;
        };
        struct NpcDisposition
        {
            ESM::RefId record;
            int disposition = 0;
            bool modified = false;
            bool operator==(const NpcDisposition&) const = default;
        };
        std::vector<Choice> choices;
        std::vector<NpcDisposition> npcDispositions;
        void addChoice(std::string_view, int);
        void seedNpcDisposition(const ESM::RefId&, int);
        void modNpcDisposition(const ESM::RefId&, int, int);
        DialogueState(const ExecutionContext&, State&, std::span<const ESM::Dialogue>, bool choicesAllowed = false,
            bool catalogue = false);
        bool catalogue() const { return mCatalogue; }
        const ESM::Dialogue& record(const ESM::RefId&, ESM::Dialogue::Type) const;
        int journalIndex(const ESM::RefId&) const;
        void setJournalIndex(const ESM::RefId&, int);
        void journal(const ESM::RefId&, int, Interpreter::Context* = nullptr);
        void setJournalText(const JournalText& value) { mJournalText = &value; }
        void setExtraQuests(std::span<const ESM::QuestState> quests) { mExtraQuests = quests; }
        void addTopic(const ESM::RefId&);
        void validate() const;
        void validateExecution(const ExecutionContext& value) const;
    private:
        ExecutionContext mExecution;
        State& mState;
        std::span<const ESM::Dialogue> mRecords;
        bool mChoicesAllowed;
        bool mCatalogue;
        const JournalText* mJournalText = nullptr;
        std::span<const ESM::QuestState> mExtraQuests;
        ESM::QuestState& quest(const ESM::RefId&);
    };
}
#endif
