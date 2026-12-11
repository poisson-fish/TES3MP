#include "dialoguemanagerimp.hpp"
#include "../tes3mp/engine_coordinator.hpp"

#include <algorithm>
#include <charconv>
#include <list>
#include <optional>
#include <sstream>

#include <components/debug/debuglog.hpp>

#include <components/esm3/dialoguestate.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/loaddial.hpp>
#include <components/esm3/loadfact.hpp>
#include <components/esm3/loadinfo.hpp>
#include <components/esm3/loadmgef.hpp>

#include <components/compiler/errorhandler.hpp>
#include <components/compiler/exception.hpp>
#include <components/compiler/locals.hpp>
#include <components/compiler/output.hpp>
#include <components/compiler/scanner.hpp>
#include <components/compiler/scriptparser.hpp>

#include <components/interpreter/defines.hpp>
#include <components/interpreter/interpreter.hpp>

#include <components/misc/resourcehelpers.hpp>

#include <components/settings/values.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/journal.hpp"
#include "../mwbase/luamanager.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/scriptmanager.hpp"
#include "../mwbase/soundmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwworld/class.hpp"
#include "../mwworld/containerstore.hpp"
#include "../mwworld/esmstore.hpp"

#include "../mwscript/compilercontext.hpp"
#include "../mwscript/extensions.hpp"
#include "../mwscript/interpretercontext.hpp"

#include "../mwmechanics/actorutil.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/npcstats.hpp"

#include "filter.hpp"
#include "keywordsearch.hpp"

namespace MWDialogue
{
    namespace
    {
        bool matchesActorCell(const ESM::DialInfo& info, const MWWorld::Ptr& actor)
        {
            if (info.mCell.empty())
                return true;
            if (!actor.isInCell() || !actor.getCell())
                return false;
            const auto world = MWBase::Environment::get().getWorld();
            const std::string_view cell = world ? world->getCellName(actor.getCell()) : std::string_view{};
            return !cell.empty() && Misc::StringUtils::ciStartsWith(cell, info.mCell.getRefIdString());
        }

        bool personalTopicForActor(std::string_view topic, const MWWorld::Ptr& actor)
        {
            if (!actor.hasLiveReference())
                return false;
            const auto& dialogues = MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>();
            const auto* record = dialogues.search(ESM::RefId::stringRefId(topic));
            return record && record->mType == ESM::Dialogue::Topic
                && std::ranges::any_of(record->mInfo, [&](const auto& info) {
                    return (info.mActor == actor.getCellRef().getRefId()
                               || (info.mActor.empty() && !info.mCell.empty()))
                        && Filter::matchesActor(actor, info) && matchesActorCell(info, actor);
                });
        }

        bool stockTopicForActor(std::string_view topic, const MWWorld::Ptr& actor)
        {
            if (!actor.hasLiveReference())
                return false;
            const auto& dialogues = MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>();
            const auto* record = dialogues.search(ESM::RefId::stringRefId(topic));
            if (!record)
                return true;
            return record->mType == ESM::Dialogue::Topic
                && std::ranges::any_of(record->mInfo, [&](const auto& info) {
                    return Filter::matchesActor(actor, info) && matchesActorCell(info, actor);
                });
        }

        // Programmatic automation/tests may pass "<topic> (story <id>)" to target a specific story
        // explicitly without exposing story IDs in the player-facing topic list.
        bool parseExplicitStorySuffix(std::string_view keyword, std::string& outTopic, uint64_t& outStory)
        {
            constexpr std::string_view marker = " (story ";
            if (keyword.size() <= marker.size() + 1 || keyword.back() != ')')
                return false;
            const size_t pos = keyword.rfind(marker);
            if (pos == std::string_view::npos || pos == 0)
                return false;
            const std::string_view digits = keyword.substr(pos + marker.size(), keyword.size() - pos - marker.size() - 1);
            if (digits.empty())
                return false;
            uint64_t parsed = 0;
            const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), parsed);
            if (ec != std::errc{} || ptr != digits.data() + digits.size() || !parsed)
                return false;
            outTopic.assign(keyword.substr(0, pos));
            outStory = parsed;
            return true;
        }

        bool blocksLocalDialogue(const TES3MP::OpenMWAdapter::EngineCoordinator* multiplayer) noexcept
        {
            if (!multiplayer)
                return false;
            const auto state = multiplayer->multiplayerState();
            if (state == TES3MP::OpenMWAdapter::MultiplayerState::Idle)
                return false;
            if (state == TES3MP::OpenMWAdapter::MultiplayerState::Ready
                && multiplayer->characterLifecycle() != TES3MP::CharacterLifecycle::EstablishedCharacter)
                return false;
            return true;
        }
    }

    DialogueManager::DialogueManager(
        const Compiler::Extensions& extensions, Translation::Storage& translationDataStorage)
        : mTranslationDataStorage(translationDataStorage)
        , mCompilerContext(MWScript::CompilerContext::Type_Dialogue)
        , mErrorHandler()
        , mTalkedTo(false)
        , mOriginalDisposition(0)
        , mCurrentDisposition(0)
        , mPermanentDispositionChange(0)
    {
        mChoice = -1;
        mIsInChoice = false;
        mGoodbye = false;
        mCompilerContext.setExtensions(&extensions);
    }

    void DialogueManager::clear()
    {
        mPersonalCallback = nullptr;
        mPersonalSpeaker.reset();
        mPersonalLastTopic.clear();
        mPersonalTopics.clear();
        mActiveSpeakerTopics.clear();
        mHasAuthoritativeSpeakerTopics = false;
        mPersonalTopicFlags.clear();
        mPersonalStory = 0;
        mPersonalRevision = UINT64_MAX;
        mPersonalAwaitingGreeting = false;
        mPersonalGreetingQueued = false;
        mQueuedPersonalTopic.reset();
        mKnownTopics.clear();
        mTalkedTo = false;
        mOriginalDisposition = 0;
        mCurrentDisposition = 0;
        mPermanentDispositionChange = 0;
        mKeywordSearch.clear();
        mKeywordSearchInitialized = false;
    }

    void DialogueManager::addTopic(const ESM::RefId& topic)
    {
        mKnownTopics.insert(topic);
    }

    const MWDialogue::KeywordSearch& DialogueManager::getKeywordSearch() const
    {
        const auto& dialogue = MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>();
        if (dialogue.getKeywordSearchModFlag() || !mKeywordSearchInitialized)
        {
            mKeywordSearch.clear();

            for (const ESM::Dialogue& topic : dialogue)
                mKeywordSearch.seed(mTranslationDataStorage.topicKeyword(topic.mStringId), topic.mStringId);

            mKeywordSearchInitialized = true;
        }

        return mKeywordSearch;
    }

    std::vector<ESM::RefId> DialogueManager::parseTopicIdsFromText(const std::string& text) const
    {
        std::vector<ESM::RefId> topicIdList;

        std::vector<KeywordSearch::Match> matches = getKeywordSearch().parseHyperText(text, mTranslationDataStorage);

        for (const auto& match : matches)
            topicIdList.push_back(ESM::RefId::stringRefId(match.mTopicId));

        return topicIdList;
    }

    void DialogueManager::addTopicsFromText(const std::string& text)
    {
        updateActorKnownTopics();

        for (const auto& topicId : parseTopicIdsFromText(text))
        {
            if (mActorKnownTopics.count(topicId))
                mKnownTopics.insert(topicId);
        }
    }

    void DialogueManager::updateOriginalDisposition()
    {
        if (mActor.getClass().isNpc())
        {
            const auto& stats = mActor.getClass().getNpcStats(mActor);
            // Disposition changed by script; discard our preconceived notions
            if (stats.getBaseDisposition() != mCurrentDisposition)
            {
                mCurrentDisposition = stats.getBaseDisposition();
                mOriginalDisposition = mCurrentDisposition;
            }
        }
    }

    void DialogueManager::presentPersonalDialogue(const TES3MP::ReliablePersonalDialogue& view)
    {
        auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (!multiplayer || !multiplayer->ownsPersonalDialogue() || mActor.isEmpty() || view.story != mPersonalStory)
            return;
        const auto speaker = multiplayer->dialogueSpeaker(mActor);
        if (!speaker || view.speaker != speaker->first || view.life != speaker->second)
            return;
        if (view.story != TES3MP::StockDialogueStory || !view.quests.empty() || !view.entries.empty())
            MWBase::Environment::get().getJournal()->selectPersonalJournal(view.story);
        mLastTopic = ESM::RefId::stringRefId(view.topic);
        mPersonalLastTopic = view.topic;
        mChoices.clear();
        for (const auto& choice : view.choices)
            mChoices.emplace_back(choice.text, choice.id);
        mIsInChoice = !mChoices.empty();
        if (view.speakerTopics)
        {
            mActiveSpeakerTopics = *view.speakerTopics;
            mHasAuthoritativeSpeakerTopics = true;
        }
        if (!view.response.empty() || !view.choices.empty() || view.goodbye || view.speakerTopics)
            mPersonalAwaitingGreeting = false;
        if (!view.response.empty() || view.goodbye)
            mGoodbye = view.goodbye;
        if (mPersonalCallback && !view.response.empty())
            mPersonalCallback->addResponse(view.topic == TES3MP::StockDialogueGreeting ? "" : view.topic, view.response);
        mPersonalRevision = view.revision;
    }

    void DialogueManager::pollPersonalDialogue()
    {
        auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (!multiplayer || !multiplayer->ownsPersonalDialogue() || mActor.isEmpty()
            || multiplayer->hasPendingPersonalDialogue())
            return;
        if (mPersonalGreetingQueued)
        {
            mPersonalGreetingQueued = false;
            const auto speaker = multiplayer->dialogueSpeaker(mActor);
            if (speaker
                && multiplayer->submitPersonalDialogue(
                    TES3MP::StockDialogueStory, *speaker, TES3MP::StockDialogueGreeting, -1))
            {
                mPersonalStory = TES3MP::StockDialogueStory;
                mPersonalAwaitingGreeting = true;
            }
            return;
        }
        if (!mQueuedPersonalTopic)
            return;
        auto queued = std::move(*mQueuedPersonalTopic);
        mQueuedPersonalTopic.reset();
        if (mGoodbye || mIsInChoice)
            return;
        const auto speaker = multiplayer->dialogueSpeaker(mActor);
        if (!speaker)
            return;
        uint64_t story = queued.story;
        std::string topic = std::move(queued.topic);
        if (!story)
        {
            const auto lower = Misc::StringUtils::lowerCase(topic);
            if (mHasAuthoritativeSpeakerTopics)
            {
                const auto activeIt = std::ranges::find_if(mActiveSpeakerTopics, [&](const auto& entry) {
                    return Misc::StringUtils::ciEqual(entry.topic, topic);
                });
                if (activeIt != mActiveSpeakerTopics.end())
                {
                    story = activeIt->story;
                    topic = activeIt->topic;
                }
            }
            if (!story)
            {
                const auto mapped = mPersonalTopics.find(lower);
                if (mapped != mPersonalTopics.end())
                {
                    story = mapped->second.first;
                    topic = mapped->second.second;
                }
            }
            if (!story)
                story = mPersonalStory;
        }
        if (story && multiplayer->submitPersonalDialogue(story, *speaker, topic, -1))
        {
            mPersonalAwaitingGreeting = false;
            mPersonalStory = story;
            if (queued.callback)
                mPersonalCallback = queued.callback;
            if (story != TES3MP::StockDialogueStory)
                MWBase::Environment::get().getJournal()->selectPersonalJournal(story);
        }
    }

    bool DialogueManager::startDialogue(const MWWorld::Ptr& actor, ResponseCallback* callback)
    {
        auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (blocksLocalDialogue(multiplayer))
        {
            const auto speaker = multiplayer->dialogueSpeaker(actor);
            if (!multiplayer->ownsPersonalDialogue() || !speaker)
                return false;
            if (mPersonalSpeaker && *mPersonalSpeaker != *speaker)
                multiplayer->closePersonalDialogue(*mPersonalSpeaker);
            mPersonalSpeaker.reset();
            mActor = actor;
            mPersonalCallback = callback;
            mPersonalStory = 0;
            mPersonalRevision = UINT64_MAX;
            mPersonalAwaitingGreeting = false;
            mPersonalGreetingQueued = false;
            mQueuedPersonalTopic.reset();
            mPersonalLastTopic.clear();
            mPersonalTopics.clear();
            mActiveSpeakerTopics.clear();
            mHasAuthoritativeSpeakerTopics = false;
            mPersonalTopicFlags.clear();
            mLastTopic = {};
            mChoices.clear();
            mIsInChoice = false;
            mGoodbye = false;
            const auto views = multiplayer->personalDialogue();
            if (views.empty())
                return false;
            const auto pendingChoice = std::ranges::find_if(views, [&](const auto& view) {
                return view.speaker == speaker->first && view.life == speaker->second
                    && (!view.choices.empty() || view.forceOpen);
            });
            if (pendingChoice != views.end())
            {
                mPersonalSpeaker = *speaker;
                mPersonalStory = pendingChoice->story;
                if (mPersonalStory != TES3MP::StockDialogueStory)
                    MWBase::Environment::get().getJournal()->selectPersonalJournal(mPersonalStory);
                multiplayer->openPersonalDialogue(*speaker);
                presentPersonalDialogue(*pendingChoice);
                return true;
            }
            const auto stock
                = std::ranges::find(views, TES3MP::StockDialogueStory, &TES3MP::ReliablePersonalDialogue::story);
            if (stock != views.end())
            {
                mPersonalStory = TES3MP::StockDialogueStory;
                if (!multiplayer->submitPersonalDialogue(
                        mPersonalStory, *speaker, TES3MP::StockDialogueGreeting, -1))
                {
                    if (!multiplayer->hasPendingPersonalDialogue())
                        return false;
                    mPersonalGreetingQueued = true;
                    multiplayer->openPersonalDialogue(*speaker);
                }
                mPersonalSpeaker = *speaker;
                mPersonalAwaitingGreeting = true;
                return true;
            }
            mPersonalSpeaker = *speaker;
            mPersonalStory = views.front().story;
            MWBase::Environment::get().getJournal()->selectPersonalJournal(mPersonalStory);
            multiplayer->openPersonalDialogue(*speaker);
            presentPersonalDialogue(views.front());
            return true;
        }
        updateGlobals();

        // Dialogue with dead actor (e.g. through script) should not be allowed.
        if (actor.getClass().getCreatureStats(actor).isDead())
            return false;

        mLastTopic = ESM::RefId();
        // Note that we intentionally don't reset mPermanentDispositionChange

        mChoice = -1;
        mIsInChoice = false;
        mGoodbye = false;
        mChoices.clear();

        mActor = actor;

        MWMechanics::CreatureStats& creatureStats = actor.getClass().getCreatureStats(actor);
        mTalkedTo = creatureStats.hasTalkedToPlayer();

        mActorKnownTopics.clear();

        // greeting
        const MWWorld::Store<ESM::Dialogue>& dialogs = MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>();

        Filter filter(actor, mChoice, mTalkedTo);

        for (const ESM::Dialogue& dialogue : dialogs)
        {
            if (dialogue.mType == ESM::Dialogue::Greeting)
            {
                // Search a response (we do not accept a fallback to "Info refusal" here)
                if (const ESM::DialInfo* info = filter.search(dialogue, false).second)
                {
                    creatureStats.talkedToPlayer();

                    if (!info->mSound.empty())
                    {
                        // TODO play sound
                    }

                    MWScript::InterpreterContext interpreterContext(&mActor.getRefData().getLocals(), mActor);
                    callback->addResponse({}, Interpreter::fixDefinesDialog(info->mResponse, interpreterContext));
                    MWBase::Environment::get().getLuaManager()->onDialogueResponse(mActor, *info, dialogue);
                    executeScript(info->mResultScript, mActor);
                    mLastTopic = dialogue.mId;

                    addTopicsFromText(info->mResponse);

                    return true;
                }
            }
        }
        return false;
    }

    std::optional<Interpreter::Program> DialogueManager::compile(const std::string& cmd, const MWWorld::Ptr& actor)
    {
        bool success = true;
        std::optional<Interpreter::Program> program;

        try
        {
            mErrorHandler.reset();

            mErrorHandler.setContext("[dialogue script]");

            std::istringstream input(cmd + "\n");

            Compiler::Scanner scanner(mErrorHandler, input, mCompilerContext.getExtensions());

            Compiler::Locals locals;

            const ESM::RefId& actorScript = actor.getClass().getScript(actor);

            if (!actorScript.empty())
            {
                // grab local variables from actor's script, if available.
                locals = MWBase::Environment::get().getScriptManager()->getLocals(actorScript);
            }

            Compiler::ScriptParser parser(mErrorHandler, mCompilerContext, locals, false);

            scanner.scan(parser);

            if (!mErrorHandler.isGood())
                success = false;

            if (success)
                program = parser.getProgram();
        }
        catch (const Compiler::SourceException& /* error */)
        {
            // error has already been reported via error handler
            success = false;
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << std::string("Dialogue error: An exception has been thrown: ") + error.what();
            success = false;
        }

        if (!success)
        {
            Log(Debug::Error) << "Error: compiling failed (dialogue script): \n" << cmd << "\n";
        }

        return program;
    }

    void DialogueManager::executeScript(const std::string& script, const MWWorld::Ptr& actor)
    {
        const auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (blocksLocalDialogue(multiplayer))
            return;
        if (const std::optional<Interpreter::Program> program = compile(script, actor))
        {
            try
            {
                if (!actor.isEmpty())
                    if (const ESM::RefId scriptId = actor.getClass().getScript(actor); !scriptId.empty())
                        if (const ESM::Script* scriptRecord = MWBase::Environment::get().getESMStore()->get<ESM::Script>().search(scriptId))
                            actor.getRefData().setLocals(*scriptRecord);
                MWScript::InterpreterContext interpreterContext(&actor.getRefData().getLocals(), actor);
                Interpreter::Interpreter interpreter;
                MWScript::installOpcodes(interpreter);
                interpreter.run(*program, interpreterContext);
            }
            catch (const std::exception& error)
            {
                Log(Debug::Error) << std::string("Dialogue error: An exception has been thrown: ") + error.what();
            }
        }
    }

    bool DialogueManager::inJournal(const ESM::RefId& topicId, const ESM::RefId& infoId) const
    {
        MWBase::Journal* journal = MWBase::Environment::get().getJournal();
        const auto topic = journal->getTopics().find(topicId);
        if (topic != journal->getTopics().end())
        {
            return std::ranges::find_if(topic->second, [&](const MWDialogue::Entry& entry) {
                return entry.mInfoId == infoId;
            }) != topic->second.end();
        }
        return false;
    }

    void DialogueManager::executeTopic(const ESM::RefId& topic, ResponseCallback* callback)
    {
        Filter filter(mActor, mChoice, mTalkedTo);

        const MWWorld::Store<ESM::Dialogue>& dialogues = MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>();

        const ESM::Dialogue& dialogue = *dialogues.find(topic);

        const auto [responseTopic, info] = filter.search(dialogue, true);

        if (info)
        {
            std::string_view title;
            if (dialogue.mType == ESM::Dialogue::Persuasion)
            {
                // Determine GMST from dialogue topic. GMSTs are:
                // sAdmireSuccess, sAdmireFail, sIntimidateSuccess, sIntimidateFail,
                // sTauntSuccess, sTauntFail, sBribeSuccess, sBribeFail
                std::string modifiedTopic = "s" + topic.getRefIdString();

                modifiedTopic.erase(std::remove(modifiedTopic.begin(), modifiedTopic.end(), ' '), modifiedTopic.end());

                const MWWorld::Store<ESM::GameSetting>& gmsts
                    = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>();

                title = gmsts.find(modifiedTopic)->mValue.getString();
            }
            else
                title = dialogue.mStringId;

            MWScript::InterpreterContext interpreterContext(&mActor.getRefData().getLocals(), mActor);
            callback->addResponse(title, Interpreter::fixDefinesDialog(info->mResponse, interpreterContext));
            MWBase::Environment::get().getLuaManager()->onDialogueResponse(mActor, *info, dialogue);

            if (dialogue.mType == ESM::Dialogue::Topic)
            {
                // Make sure the returned DialInfo is from the Dialogue we supplied. If could also be from the Info
                // refusal group, in which case it should not be added to the journal.
                if (responseTopic == &dialogue)
                    MWBase::Environment::get().getJournal()->addTopic(topic, info->mId, mActor);
            }

            mLastTopic = topic;

            executeScript(info->mResultScript, mActor);

            addTopicsFromText(info->mResponse);
        }
    }

    const ESM::Dialogue* DialogueManager::searchDialogue(const ESM::RefId& id)
    {
        return MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>().search(id);
    }

    void DialogueManager::updateGlobals()
    {
        MWBase::Environment::get().getWorld()->updateDialogueGlobals();
    }

    void DialogueManager::updateActorKnownTopics()
    {
        updateGlobals();

        mActorKnownTopics.clear();

        const auto& dialogs = MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>();

        Filter filter(mActor, -1, mTalkedTo);

        for (const auto& dialog : dialogs)
        {
            if (dialog.mType == ESM::Dialogue::Topic)
            {
                const auto* answer = filter.search(dialog, true).second;
                const auto& topicId = dialog.mId;

                if (answer != nullptr)
                {
                    int topicFlags = 0;
                    if (!inJournal(topicId, answer->mId))
                    {
                        // Does this dialogue contains some actor-specific answer?
                        if (answer->mActor == mActor.getCellRef().getRefId())
                            topicFlags |= MWBase::DialogueManager::TopicType::Specific;
                    }
                    else
                        topicFlags |= MWBase::DialogueManager::TopicType::Exhausted;
                    mActorKnownTopics.insert(std::make_pair(dialog.mId, ActorKnownTopicInfo{ topicFlags, answer }));
                }
            }
        }

        // If response to a topic leads to a new topic, the original topic is not exhausted.

        for (auto& [dialogId, topicInfo] : mActorKnownTopics)
        {
            // If the topic is not marked as exhausted, we don't need to do anything about it.
            // If the topic will not be shown to the player, the flag actually does not matter.

            if (!(topicInfo.mFlags & MWBase::DialogueManager::TopicType::Exhausted) || !mKnownTopics.count(dialogId))
                continue;

            for (const auto& topicId : parseTopicIdsFromText(topicInfo.mInfo->mResponse))
            {
                if (mActorKnownTopics.count(topicId) && !mKnownTopics.count(topicId))
                {
                    topicInfo.mFlags &= ~MWBase::DialogueManager::TopicType::Exhausted;
                    break;
                }
            }
        }
    }

    std::list<std::string> DialogueManager::getAvailableTopics()
    {
        auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (multiplayer && multiplayer->ownsPersonalDialogue())
        {
            std::list<std::string> topics;
            mPersonalTopics.clear();
            mPersonalTopicFlags.clear();
            if (mPersonalAwaitingGreeting)
                return topics;

            if (mHasAuthoritativeSpeakerTopics)
            {
                std::set<std::string> emitted;
                for (const auto& entry : mActiveSpeakerTopics)
                {
                    const auto lower = Misc::StringUtils::lowerCase(entry.topic);
                    if (!emitted.insert(lower).second)
                        continue;
                    mPersonalTopics.emplace(lower, std::pair{ entry.story, entry.topic });
                    if (entry.flags)
                        mPersonalTopicFlags.emplace(ESM::RefId::stringRefId(entry.topic), int(entry.flags));
                    topics.push_back(entry.topic);
                }
                topics.sort(Misc::StringUtils::ciLess);
                return topics;
            }

            const auto views = multiplayer->personalDialogue();
            const auto stock
                = std::ranges::find(views, TES3MP::StockDialogueStory, &TES3MP::ReliablePersonalDialogue::story);
            std::set<std::string> emitted;
            // Fallback when no authoritative speakerTopics have been received (e.g., non-stock fixtures).
            // Prefer quest stories over StockDialogueStory and never emit "(story N)" suffixes in UI labels.
            for (int pass = 0; pass < 2; ++pass)
            {
                for (const auto& view : views)
                {
                    const bool isStock = view.story == TES3MP::StockDialogueStory;
                    if ((pass == 0) == isStock)
                        continue;
                    for (const auto& topic : view.topics)
                    {
                        if (stock != views.end())
                        {
                            if (!isStock && !personalTopicForActor(topic, mActor))
                                continue;
                            if (isStock && !stockTopicForActor(topic, mActor))
                                continue;
                        }
                        const auto lower = Misc::StringUtils::lowerCase(topic);
                        if (!emitted.insert(lower).second)
                            continue;
                        mPersonalTopics.emplace(lower, std::pair{ view.story, topic });
                        topics.push_back(topic);
                    }
                }
            }
            topics.sort(Misc::StringUtils::ciLess);
            return topics;
        }
        updateActorKnownTopics();

        std::list<std::string> keywordList;
        const auto& store = MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>();
        for (const auto& [topic, topicInfo] : mActorKnownTopics)
        {
            // does the player know the topic?
            if (mKnownTopics.contains(topic))
                keywordList.push_back(store.find(topic)->mStringId);
        }

        // sort again, because the previous sort was case-sensitive
        keywordList.sort(Misc::StringUtils::ciLess);
        return keywordList;
    }

    int DialogueManager::getTopicFlag(const ESM::RefId& topicId) const
    {
        if (const auto personal = mPersonalTopicFlags.find(topicId); personal != mPersonalTopicFlags.end())
            return personal->second;
        auto known = mActorKnownTopics.find(topicId);
        if (known != mActorKnownTopics.end())
            return known->second.mFlags;
        return 0;
    }

    void DialogueManager::keywordSelected(std::string_view keyword, ResponseCallback* callback)
    {
        auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (multiplayer && multiplayer->ownsPersonalDialogue())
        {
            if (mIsInChoice)
                return;
            const auto views = multiplayer->personalDialogue();
            uint64_t story = 0;
            std::string topic;
            if (const auto found = mPersonalTopics.find(Misc::StringUtils::lowerCase(keyword));
                found != mPersonalTopics.end())
            {
                story = found->second.first;
                topic = found->second.second;
            }
            else if (parseExplicitStorySuffix(keyword, topic, story))
            {
                const auto viewIt = std::ranges::find(views, story, &TES3MP::ReliablePersonalDialogue::story);
                if (viewIt != views.end())
                {
                    const auto topicIt = std::ranges::find_if(viewIt->topics, [&](const auto& candidate) {
                        return Misc::StringUtils::ciEqual(candidate, topic);
                    });
                    if (topicIt != viewIt->topics.end())
                        topic = *topicIt;
                }
            }
            else
            {
                topic.assign(keyword);
                if (!mPersonalAwaitingGreeting)
                    story = mPersonalStory;
            }
            const auto speaker = multiplayer->dialogueSpeaker(mActor);
            const auto pending = std::ranges::find_if(views, [&](const auto& view) {
                return view.story == story && speaker && view.speaker == speaker->first
                    && view.life == speaker->second && Misc::StringUtils::ciEqual(view.topic, topic)
                    && !view.choices.empty();
            });
            if (pending != views.end())
            {
                mPersonalAwaitingGreeting = false;
                mPersonalGreetingQueued = false;
                mQueuedPersonalTopic.reset();
                mPersonalStory = story;
                if (story != TES3MP::StockDialogueStory)
                    MWBase::Environment::get().getJournal()->selectPersonalJournal(story);
                mPersonalCallback = callback;
                mPersonalRevision = UINT64_MAX;
                auto restored = *pending;
                restored.response.clear();
                restored.messages.clear();
                restored.goodbye = false;
                restored.speakerTopics.reset();
                presentPersonalDialogue(restored);
                return;
            }
            if (speaker && story && multiplayer->submitPersonalDialogue(story, *speaker, topic, -1))
            {
                mPersonalAwaitingGreeting = false;
                mPersonalGreetingQueued = false;
                mQueuedPersonalTopic.reset();
                mPersonalStory = story;
                if (story != TES3MP::StockDialogueStory)
                    MWBase::Environment::get().getJournal()->selectPersonalJournal(story);
                mPersonalCallback = callback;
            }
            else if (speaker && multiplayer->hasPendingPersonalDialogue())
            {
                mQueuedPersonalTopic = QueuedPersonalTopic{ story, topic, callback };
            }
            return;
        }
        if (blocksLocalDialogue(multiplayer))
            return;
        if (!mIsInChoice)
        {
            const ESM::Dialogue* dialogue = searchDialogue(ESM::RefId::stringRefId(keyword));
            if (dialogue && dialogue->mType == ESM::Dialogue::Topic)
            {
                executeTopic(dialogue->mId, callback);
            }
        }
    }

    bool DialogueManager::isInChoice() const
    {
        return mIsInChoice;
    }

    void DialogueManager::goodbyeSelected()
    {
        auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (blocksLocalDialogue(multiplayer))
        {
            if (mPersonalSpeaker && multiplayer->ownsPersonalDialogue())
                multiplayer->closePersonalDialogue(*mPersonalSpeaker);
            mPersonalSpeaker.reset();
            mActor = MWWorld::Ptr();
            mPersonalCallback = nullptr;
            mPersonalStory = 0;
            mPersonalRevision = UINT64_MAX;
            mPersonalAwaitingGreeting = false;
            mPersonalGreetingQueued = false;
            mQueuedPersonalTopic.reset();
            mPersonalLastTopic.clear();
            mPersonalTopics.clear();
            mActiveSpeakerTopics.clear();
            mHasAuthoritativeSpeakerTopics = false;
            mPersonalTopicFlags.clear();
            mChoices.clear();
            mIsInChoice = false;
            mGoodbye = false;
            mLastTopic = {};
            return;
        }
        // Apply disposition change to NPC's base disposition if we **think** we need to change something
        if ((mPermanentDispositionChange || mOriginalDisposition != mCurrentDisposition) && mActor.getClass().isNpc())
        {
            updateOriginalDisposition();
            MWMechanics::NpcStats& npcStats = mActor.getClass().getNpcStats(mActor);

            // Get the sum of disposition effects minus charm (shouldn't be made permanent)
            npcStats.setBaseDisposition(0);
            int zero = static_cast<int>(
                MWBase::Environment::get().getMechanicsManager()->getDerivedDisposition(mActor, false)
                - npcStats.getMagicEffects().getOrDefault(ESM::MagicEffect::Charm).getMagnitude());

            // Clamp new permanent disposition to avoid negative derived disposition (can be caused by intimidate)
            int disposition = std::clamp(mOriginalDisposition + mPermanentDispositionChange, -zero, 100 - zero);
            npcStats.setBaseDisposition(disposition);
        }
        mPermanentDispositionChange = 0;
        mOriginalDisposition = 0;
        mCurrentDisposition = 0;
    }

    void DialogueManager::questionAnswered(int answer, ResponseCallback* callback)
    {
        auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (multiplayer && multiplayer->ownsPersonalDialogue())
        {
            const auto speaker = multiplayer->dialogueSpeaker(mActor);
            const std::string& topicName = mPersonalLastTopic.empty() ? mLastTopic.toString() : mPersonalLastTopic;
            if (mIsInChoice && speaker
                && multiplayer->submitPersonalDialogue(mPersonalStory, *speaker, topicName, answer))
                mPersonalCallback = callback;
            return;
        }
        if (blocksLocalDialogue(multiplayer))
            return;
        mChoice = answer;

        const ESM::Dialogue* dialogue = searchDialogue(mLastTopic);
        if (dialogue)
        {
            Filter filter(mActor, mChoice, mTalkedTo);

            if (dialogue->mType == ESM::Dialogue::Topic || dialogue->mType == ESM::Dialogue::Greeting)
            {
                const auto [responseTopic, info] = filter.search(*dialogue, true);
                if (info)
                {
                    const std::string& text = info->mResponse;
                    addTopicsFromText(text);

                    mChoice = -1;
                    mIsInChoice = false;
                    mChoices.clear();

                    MWScript::InterpreterContext interpreterContext(&mActor.getRefData().getLocals(), mActor);
                    callback->addResponse({}, Interpreter::fixDefinesDialog(text, interpreterContext));
                    MWBase::Environment::get().getLuaManager()->onDialogueResponse(mActor, *info, *dialogue);

                    if (dialogue->mType == ESM::Dialogue::Topic)
                    {
                        // Make sure the returned DialInfo is from the Dialogue we supplied. If could also be from the
                        // Info refusal group, in which case it should not be added to the journal
                        if (responseTopic == dialogue)
                            MWBase::Environment::get().getJournal()->addTopic(mLastTopic, info->mId, mActor);
                    }

                    executeScript(info->mResultScript, mActor);
                }
                else
                {
                    mChoice = -1;
                    mIsInChoice = false;
                    mChoices.clear();
                }
            }
        }

        updateActorKnownTopics();
    }

    void DialogueManager::addChoice(std::string_view text, int choice)
    {
        mIsInChoice = true;
        mChoices.emplace_back(text, choice);
    }

    const std::vector<std::pair<std::string, int>>& DialogueManager::getChoices() const
    {
        return mChoices;
    }

    bool DialogueManager::isGoodbye() const
    {
        return mGoodbye;
    }

    void DialogueManager::goodbye()
    {
        mIsInChoice = false;
        mGoodbye = true;
    }

    void DialogueManager::persuade(int type, ResponseCallback* callback)
    {
        auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (blocksLocalDialogue(multiplayer))
        {
            if (!multiplayer || !multiplayer->ownsPersonalDialogue() || mActor.isEmpty() || type < 0 || type > 5)
                return;
            if (const auto speaker = multiplayer->dialogueSpeaker(mActor))
            {
                if (callback)
                    mPersonalCallback = callback;
                mPersonalStory = TES3MP::StockDialogueStory;
                (void)multiplayer->submitPersonalDialogue(
                    TES3MP::StockDialogueStory, *speaker, TES3MP::StockDialoguePersuade, type);
            }
            return;
        }
        bool success;
        int temp, perm;
        MWBase::Environment::get().getMechanicsManager()->getPersuasionDispositionChange(
            mActor, MWBase::MechanicsManager::PersuasionType(type), success, temp, perm);
        updateOriginalDisposition();
        if (temp > 0 && perm > 0 && mOriginalDisposition + perm + mPermanentDispositionChange < 0)
            perm = -(mOriginalDisposition + mPermanentDispositionChange);
        mCurrentDisposition += temp;
        mActor.getClass().getNpcStats(mActor).setBaseDisposition(mCurrentDisposition);
        mPermanentDispositionChange += perm;

        MWWorld::Ptr player = MWMechanics::getPlayer();
        player.getClass().skillUsageSucceeded(
            player, ESM::Skill::Speechcraft, success ? ESM::Skill::Speechcraft_Success : ESM::Skill::Speechcraft_Fail);

        if (success)
        {
            int gold = 0;
            if (type == MWBase::MechanicsManager::PT_Bribe10)
                gold = 10;
            else if (type == MWBase::MechanicsManager::PT_Bribe100)
                gold = 100;
            else if (type == MWBase::MechanicsManager::PT_Bribe1000)
                gold = 1000;

            if (gold)
            {
                player.getClass().getContainerStore(player).remove(MWWorld::ContainerStore::sGoldId, gold);
                mActor.getClass().getContainerStore(mActor).add(MWWorld::ContainerStore::sGoldId, gold);
            }
        }

        std::string text;

        if (type == MWBase::MechanicsManager::PT_Admire)
            text = "Admire";
        else if (type == MWBase::MechanicsManager::PT_Taunt)
            text = "Taunt";
        else if (type == MWBase::MechanicsManager::PT_Intimidate)
            text = "Intimidate";
        else
        {
            text = "Bribe";
        }

        executeTopic(ESM::RefId::stringRefId(text + (success ? " Success" : " Fail")), callback);
    }

    void DialogueManager::applyBarterDispositionChange(int delta)
    {
        const auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (blocksLocalDialogue(multiplayer))
            return;
        if (!mActor.isEmpty() && mActor.getClass().isNpc())
        {
            updateOriginalDisposition();
            mCurrentDisposition += delta;
            mActor.getClass().getNpcStats(mActor).setBaseDisposition(mCurrentDisposition);
            if (Settings::game().mBarterDispositionChangeIsPermanent)
                mPermanentDispositionChange += delta;
        }
    }

    bool DialogueManager::checkServiceRefused(ResponseCallback* callback, ServiceType service)
    {
        const auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (blocksLocalDialogue(multiplayer))
            return true;
        Filter filter(mActor, service, mTalkedTo);

        const MWWorld::Store<ESM::Dialogue>& dialogues = MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>();

        const ESM::Dialogue& dialogue = *dialogues.find(ESM::RefId::stringRefId("Service Refusal"));

        std::vector<Filter::Response> infos = filter.list(dialogue, false, false, true);
        if (!infos.empty())
        {
            const ESM::DialInfo* info = infos[0].second;

            addTopicsFromText(info->mResponse);

            const MWWorld::Store<ESM::GameSetting>& gmsts
                = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>();

            MWScript::InterpreterContext interpreterContext(&mActor.getRefData().getLocals(), mActor);

            callback->addResponse(gmsts.find("sServiceRefusal")->mValue.getString(),
                Interpreter::fixDefinesDialog(info->mResponse, interpreterContext));
            MWBase::Environment::get().getLuaManager()->onDialogueResponse(mActor, *info, dialogue);

            executeScript(info->mResultScript, mActor);
            return true;
        }
        return false;
    }

    bool DialogueManager::say(const MWWorld::Ptr& actor, const ESM::RefId& topic)
    {
        MWBase::SoundManager* sndMgr = MWBase::Environment::get().getSoundManager();
        if (sndMgr->sayActive(actor))
        {
            // Actor is already saying something.
            return false;
        }

        if (actor.getClass().isNpc() && MWBase::Environment::get().getWorld()->isSwimming(actor))
        {
            // NPCs don't talk while submerged
            return false;
        }

        if (actor.getClass().getCreatureStats(actor).getKnockedDown())
        {
            // Unconscious actors can not speak
            return false;
        }

        const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();
        const ESM::Dialogue* dial = store.get<ESM::Dialogue>().find(topic);

        const MWMechanics::CreatureStats& creatureStats = actor.getClass().getCreatureStats(actor);
        Filter filter(actor, 0, creatureStats.hasTalkedToPlayer());
        const ESM::DialInfo* info = filter.search(*dial, false).second;
        if (info != nullptr)
        {
            MWBase::WindowManager* winMgr = MWBase::Environment::get().getWindowManager();
            if (Settings::gui().mSubtitles)
                winMgr->messageBox(info->mResponse);
            if (!info->mSound.empty())
                sndMgr->say(actor, Misc::ResourceHelpers::correctSoundPath(VFS::Path::Normalized(info->mSound)));
            if (!info->mResultScript.empty())
                executeScript(info->mResultScript, actor);
            MWBase::Environment::get().getLuaManager()->onDialogueResponse(actor, *info, *dial);
        }
        return info != nullptr;
    }

    size_t DialogueManager::countSavedGameRecords() const
    {
        return 1; // known topics
    }

    void DialogueManager::write(ESM::ESMWriter& writer, Loading::Listener& progress) const
    {
        ESM::DialogueState state;

        state.mKnownTopics.reserve(mKnownTopics.size());
        std::copy(mKnownTopics.begin(), mKnownTopics.end(), std::back_inserter(state.mKnownTopics));

        state.mChangedFactionReaction = mChangedFactionReaction;

        writer.startRecord(ESM::REC_DIAS);
        state.save(writer);
        writer.endRecord(ESM::REC_DIAS);
    }

    void DialogueManager::readRecord(ESM::ESMReader& reader, uint32_t type)
    {
        if (type == ESM::REC_DIAS)
        {
            const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();

            ESM::DialogueState state;
            state.load(reader);

            for (const auto& knownTopic : state.mKnownTopics)
                if (store.get<ESM::Dialogue>().search(knownTopic))
                    mKnownTopics.insert(knownTopic);

            mChangedFactionReaction = state.mChangedFactionReaction;
        }
    }

    void DialogueManager::modFactionReaction(const ESM::RefId& faction1, const ESM::RefId& faction2, int diff)
    {
        // Make sure the factions exist
        MWBase::Environment::get().getESMStore()->get<ESM::Faction>().find(faction1);
        MWBase::Environment::get().getESMStore()->get<ESM::Faction>().find(faction2);

        int newValue = getFactionReaction(faction1, faction2) + diff;

        auto& map = mChangedFactionReaction[faction1];
        map[faction2] = newValue;
    }

    void DialogueManager::setFactionReaction(const ESM::RefId& faction1, const ESM::RefId& faction2, int absolute)
    {
        // Make sure the factions exist
        MWBase::Environment::get().getESMStore()->get<ESM::Faction>().find(faction1);
        MWBase::Environment::get().getESMStore()->get<ESM::Faction>().find(faction2);

        auto& map = mChangedFactionReaction[faction1];
        map[faction2] = absolute;
    }

    int DialogueManager::getFactionReaction(const ESM::RefId& faction1, const ESM::RefId& faction2) const
    {
        ModFactionReactionMap::const_iterator map = mChangedFactionReaction.find(faction1);
        if (map != mChangedFactionReaction.end())
        {
            auto it = map->second.find(faction2);
            if (it != map->second.end())
                return it->second;
        }

        const ESM::Faction* faction = MWBase::Environment::get().getESMStore()->get<ESM::Faction>().find(faction1);

        auto it = faction->mReactions.begin();
        for (; it != faction->mReactions.end(); ++it)
        {
            if (it->first == faction2)
                return it->second;
        }
        return 0;
    }

    const std::map<ESM::RefId, int>* DialogueManager::getFactionReactionOverrides(const ESM::RefId& faction) const
    {
        // Make sure the faction exists
        MWBase::Environment::get().getESMStore()->get<ESM::Faction>().find(faction);

        const auto found = mChangedFactionReaction.find(faction);
        if (found != mChangedFactionReaction.end())
            return &found->second;
        return nullptr;
    }

    void DialogueManager::clearInfoActor(const MWWorld::Ptr& actor) const
    {
        if (actor == mActor && !mLastTopic.empty())
        {
            MWBase::Environment::get().getJournal()->removeLastAddedTopicResponse(
                mLastTopic, actor.getClass().getName(actor));
        }
    }
}
