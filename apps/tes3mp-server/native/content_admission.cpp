#include "content_admission.hpp"

#include <apps/openmw/mwdialogue/filter.hpp>
#include <apps/openmw/mwworld/globals.hpp>
#include <apps/openmw/mwworld/inventoryrecordid.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <apps/openmw/mwworld/placedrefid.hpp>
#include <components/debug/debuglog.hpp>
#include <components/esm3/loadcont.hpp>
#include <components/esm3/loadglob.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/misc/strings/algorithm.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <map>
#include <set>

namespace TES3MP::Native
{
    namespace
    {
        bool isCalendarGlobal(const ESM::RefId& id)
        {
            static const std::array calendar{
                MWWorld::Globals::sGameHour.getValue(),
                MWWorld::Globals::sDay.getValue(),
                MWWorld::Globals::sMonth.getValue(),
                MWWorld::Globals::sYear.getValue(),
                MWWorld::Globals::sDaysPassed.getValue(),
                MWWorld::Globals::sTimeScale.getValue()
            };
            return std::ranges::any_of(calendar, [&](const auto& name) { return id == name; });
        }

        void appendUnique(std::vector<ESM::RefId>& target, const ESM::RefId& id, size_t limit)
        {
            if (id.empty() || target.size() >= limit) return;
            if (std::ranges::find(target, id) == target.end()) target.push_back(id);
        }

        bool isIdentStart(unsigned char ch)
        {
            return std::isalpha(ch) || ch == '_';
        }

        bool isIdentChar(unsigned char ch)
        {
            return std::isalnum(ch) || ch == '_' || ch == '-' || ch == '\'';
        }

        struct Token
        {
            std::string text;
            bool quoted = false;
            bool arrow = false;
            bool dot = false;
        };

        std::vector<Token> tokenizeLine(std::string_view line)
        {
            std::vector<Token> tokens;
            size_t i = 0;
            while (i < line.size())
            {
                const unsigned char ch = static_cast<unsigned char>(line[i]);
                if (ch == ';') break;
                if (std::isspace(ch) || ch == ',' || ch == '(' || ch == ')')
                {
                    ++i;
                    continue;
                }
                if (ch == '"')
                {
                    ++i;
                    const size_t start = i;
                    while (i < line.size() && line[i] != '"') ++i;
                    tokens.push_back({std::string(line.substr(start, i - start)), true, false, false});
                    if (i < line.size()) ++i;
                    continue;
                }
                if (ch == '-' && i + 1 < line.size() && line[i + 1] == '>')
                {
                    tokens.push_back({"->", false, true, false});
                    i += 2;
                    continue;
                }
                if (ch == '.')
                {
                    tokens.push_back({".", false, false, true});
                    ++i;
                    continue;
                }
                if (isIdentStart(ch))
                {
                    const size_t start = i;
                    ++i;
                    while (i < line.size() && isIdentChar(static_cast<unsigned char>(line[i]))) ++i;
                    tokens.push_back({std::string(line.substr(start, i - start)), false, false, false});
                    continue;
                }
                ++i;
            }
            return tokens;
        }

        bool isSupportedInventoryItem(const MWWorld::ESMStore& store, const ESM::RefId& id)
        {
            if (id.empty() || !id.is<ESM::StringRefId>() || id == ESM::RefId::stringRefId("gold_001"))
                return false;
            const auto type = store.find(id);
            switch (type)
            {
                case ESM::REC_ALCH:
                case ESM::REC_APPA:
                case ESM::REC_ARMO:
                case ESM::REC_BOOK:
                case ESM::REC_CLOT:
                case ESM::REC_INGR:
                case ESM::REC_LIGH:
                case ESM::REC_LOCK:
                case ESM::REC_MISC:
                case ESM::REC_PROB:
                case ESM::REC_REPA:
                case ESM::REC_WEAP:
                    return true;
                default:
                    return false;
            }
        }

        bool validInfoBounds(const ESM::DialInfo& info, bool topic)
        {
            if (info.mId.empty() || !info.mId.is<ESM::StringRefId>()
                || info.mId.getRefIdString().size() > MWScript::WorldScript::MaximumNameBytes
                || info.mId.getRefIdString().find('\0') != std::string_view::npos
                || info.mQuestStatus < ESM::DialInfo::QS_None || info.mQuestStatus > ESM::DialInfo::QS_Restart
                || (topic && (info.mData.mDisposition < 0 || info.mData.mDisposition > 100))
                || info.mResponse.size() > 4096 || info.mResponse.find('\0') != std::string_view::npos
                || info.mResultScript.size() > MWScript::WorldScript::MaximumSourceBytes
                || info.mSelects.size() > 16)
                return false;
            for (const auto& name : {info.mActor, info.mRace, info.mClass, info.mFaction, info.mPcFaction, info.mCell})
                if (!name.empty() && (!name.is<ESM::StringRefId>()
                        || name.getRefIdString().size() > MWScript::WorldScript::MaximumNameBytes
                        || name.getRefIdString().find('\0') != std::string_view::npos))
                    return false;
            for (const auto& select : info.mSelects)
            {
                if (select.mVariable.size() > MWScript::WorldScript::MaximumNameBytes
                    || select.mVariable.find('\0') != std::string_view::npos)
                    return false;
                if (const auto* value = std::get_if<float>(&select.mValue))
                    if (!std::isfinite(*value)) return false;
            }
            return true;
        }
    }

    ScriptTextAnalysis analyzeScriptText(const MWWorld::ESMStore& store, std::string_view text)
    {
        ScriptTextAnalysis analysis;
        if (text.empty() || text.size() > MWScript::WorldScript::MaximumSourceBytes)
            return analysis;

        std::set<std::string> locals;
        std::vector<std::vector<Token>> lines;
        size_t pos = 0;
        while (pos < text.size())
        {
            size_t end = text.find('\n', pos);
            if (end == std::string_view::npos) end = text.size();
            std::string_view line = text.substr(pos, end - pos);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            pos = end + 1;
            auto tokens = tokenizeLine(line);
            if (tokens.empty()) continue;
            if (!tokens[0].quoted && tokens.size() >= 2
                && (Misc::StringUtils::ciEqual(tokens[0].text, "short")
                    || Misc::StringUtils::ciEqual(tokens[0].text, "long")
                    || Misc::StringUtils::ciEqual(tokens[0].text, "float")))
            {
                locals.insert(Misc::StringUtils::lowerCase(tokens[1].text));
            }
            lines.push_back(std::move(tokens));
        }

        const auto& globals = store.get<ESM::Global>();
        const auto& scripts = store.get<ESM::Script>();
        const auto& dialogues = store.get<ESM::Dialogue>();
        const auto& npcs = store.get<ESM::NPC>();
        const auto& containers = store.get<ESM::Container>();

        for (const auto& tokens : lines)
        {
            for (size_t i = 0; i < tokens.size(); ++i)
            {
                const auto& tok = tokens[i];
                if (tok.arrow || tok.dot || tok.text.empty()) continue;

                // Explicit reference target: <ref>->
                if (i + 1 < tokens.size() && tokens[i + 1].arrow)
                {
                    if (!Misc::StringUtils::ciEqual(tok.text, "player"))
                    {
                        const auto refId = ESM::RefId::stringRefId(tok.text);
                        if (const auto* sc = scripts.search(refId))
                            appendUnique(analysis.companions, sc->mId, PersonalScripts::MaximumScriptsPerBank);
                        else if (npcs.search(refId) || containers.search(refId))
                            appendUnique(analysis.foreignRefs, refId, 64);
                    }
                    continue;
                }

                // Script member access: <script>.<local>
                if (!tok.quoted && i + 2 < tokens.size() && tokens[i + 1].dot)
                {
                    if (const auto* sc = scripts.search(ESM::RefId::stringRefId(tok.text)))
                        appendUnique(analysis.companions, sc->mId, PersonalScripts::MaximumScriptsPerBank);
                    continue;
                }

                // Skip member name after dot.
                if (i > 0 && tokens[i - 1].dot) continue;

                if (!tok.quoted)
                {
                    if (Misc::StringUtils::ciEqual(tok.text, "onactivate"))
                        analysis.hasOnActivate = true;

                    if (i + 1 < tokens.size() && !tokens[i + 1].arrow && !tokens[i + 1].dot)
                    {
                        const auto nextId = ESM::RefId::stringRefId(tokens[i + 1].text);
                        if (Misc::StringUtils::ciEqual(tok.text, "startscript")
                            || Misc::StringUtils::ciEqual(tok.text, "stopscript")
                            || Misc::StringUtils::ciEqual(tok.text, "scriptrunning"))
                        {
                            if (const auto* sc = scripts.search(nextId))
                                appendUnique(analysis.companions, sc->mId, PersonalScripts::MaximumScriptsPerBank);
                            continue;
                        }
                        if (Misc::StringUtils::ciEqual(tok.text, "journal")
                            || Misc::StringUtils::ciEqual(tok.text, "setjournalindex")
                            || Misc::StringUtils::ciEqual(tok.text, "getjournalindex"))
                        {
                            if (const auto* dial = dialogues.search(nextId); dial && dial->mType == ESM::Dialogue::Journal)
                                appendUnique(analysis.journals, dial->mId, MWScript::DialogueState::MaximumRecords);
                            continue;
                        }
                        if (Misc::StringUtils::ciEqual(tok.text, "getitemcount")
                            || Misc::StringUtils::ciEqual(tok.text, "additem")
                            || Misc::StringUtils::ciEqual(tok.text, "removeitem"))
                        {
                            if (isSupportedInventoryItem(store, nextId))
                                appendUnique(analysis.items, nextId, 64);
                            continue;
                        }
                    }

                    // Candidate non-calendar ESM::Global identifier.
                    if (!Misc::StringUtils::ciEqual(tok.text, "begin")
                        && !Misc::StringUtils::ciEqual(tok.text, "end")
                        && (i == 0 || (!Misc::StringUtils::ciEqual(tokens[i - 1].text, "begin")
                                       && !Misc::StringUtils::ciEqual(tokens[i - 1].text, "end")
                                       && !Misc::StringUtils::ciEqual(tokens[i - 1].text, "short")
                                       && !Misc::StringUtils::ciEqual(tokens[i - 1].text, "long")
                                       && !Misc::StringUtils::ciEqual(tokens[i - 1].text, "float"))))
                    {
                        const std::string lower = Misc::StringUtils::lowerCase(tok.text);
                        if (!locals.contains(lower))
                        {
                            if (const auto* glob = globals.search(ESM::RefId::stringRefId(tok.text));
                                glob && !isCalendarGlobal(glob->mId))
                                appendUnique(analysis.globals, glob->mId, MWScript::WorldScript::MaximumGlobals);
                        }
                    }
                }
            }
        }
        return analysis;
    }

    std::vector<ESM::Script> discoverCompanionScripts(const MWWorld::ESMStore& store,
        const ESM::Script& primary, size_t maxScripts)
    {
        std::vector<ESM::Script> bank;
        if (!maxScripts) return bank;
        bank.push_back(primary);
        for (size_t idx = 0; idx < bank.size() && bank.size() < maxScripts; ++idx)
        {
            const auto analysis = analyzeScriptText(store, bank[idx].mScriptText);
            for (const auto& companionId : analysis.companions)
            {
                if (bank.size() >= maxScripts) break;
                if (std::ranges::any_of(bank, [&](const auto& existing) { return existing.mId == companionId; }))
                    continue;
                if (const auto* companion = store.get<ESM::Script>().search(companionId))
                    bank.push_back(*companion);
            }
        }
        return bank;
    }

    AdmittedContentStories discoverAdmittedStories(
        const MWWorld::ESMStore& store,
        std::string_view contentFingerprint,
        std::span<const BoundNpcPlacement> npcs,
        std::span<const BoundContainerPlacement> containers,
        const ESM::RefId& sharedScript,
        CredentialCrypto& crypto,
        const std::function<bool(ESM::RefId, uint64_t)>& validateDisableEncounter,
        uint64_t storyIdBase,
        std::span<const uint64_t> reservedStoryIds)
    {
        AdmittedContentStories result;
        std::set<uint64_t> usedStoryIds(reservedStoryIds.begin(), reservedStoryIds.end());
        usedStoryIds.insert(StockDialogueStory);
        uint64_t nextStoryId = storyIdBase;
        const auto allocateStoryId = [&]() {
            while (!nextStoryId || usedStoryIds.contains(nextStoryId)) ++nextStoryId;
            usedStoryIds.insert(nextStoryId);
            return nextStoryId++;
        };

        // Pre-index authored non-currency container stacks across bound cells.
        struct StackLocation { uint64_t container = 0; int count = 0; };
        std::map<ESM::RefId, std::vector<StackLocation>> itemSources;
        for (const auto& placed : containers)
        {
            if (placed.leveled || placed.trapped || placed.keyed) continue;
            const auto* cont = store.get<ESM::Container>().search(placed.base);
            if (!cont) continue;
            for (const auto& item : cont->mInventory.mList)
            {
                if (item.mCount <= 0 || item.mCount > 100) continue;
                const auto itemId = item.mItem;
                if (!isSupportedInventoryItem(store, itemId)) continue;
                itemSources[itemId].push_back({placed.placement, item.mCount});
            }
        }

        // Prepare deterministic speaker references for dialogue matching.
        std::vector<BoundNpcPlacement> sortedNpcs(npcs.begin(), npcs.end());
        std::ranges::sort(sortedNpcs, {}, &BoundNpcPlacement::placement);
        std::set<ESM::RefId> boundNpcBases;
        std::map<ESM::RefId, std::vector<const BoundNpcPlacement*>> npcsByScript;
        for (const auto& placed : sortedNpcs)
        {
            boundNpcBases.insert(placed.base);
            const auto* npc = store.get<ESM::NPC>().search(placed.base);
            if (!npc || npc->mScript.empty() || npc->mScript == sharedScript)
                continue;
            npcsByScript[npc->mScript].push_back(&placed);
        }

        std::vector<BoundContainerPlacement> sortedContainers(containers.begin(), containers.end());
        std::ranges::sort(sortedContainers, {}, &BoundContainerPlacement::placement);
        std::set<ESM::RefId> boundContainerBases;
        std::map<ESM::RefId, std::vector<const BoundContainerPlacement*>> containersByScript;
        for (const auto& placed : sortedContainers)
        {
            boundContainerBases.insert(placed.base);
            const auto* cont = store.get<ESM::Container>().search(placed.base);
            if (!cont || cont->mScript.empty() || cont->mScript == sharedScript
                || !cont->mInventory.mList.empty() || placed.locked || placed.trapped || placed.keyed)
                continue;
            containersByScript[cont->mScript].push_back(&placed);
        }

        const auto resolveGlobals = [&](std::span<const ESM::RefId> ids) {
            std::vector<ESM::Global> out;
            out.reserve(ids.size());
            for (const auto& id : ids)
                if (const auto* glob = store.get<ESM::Global>().search(id))
                    out.push_back(*glob);
            return out;
        };

        // 1. Discover & capability-gate scripted NPC stories.
        for (const auto& placed : sortedNpcs)
        {
            if (result.stories.size() >= PersonalScripts::MaximumStories) break;
            const auto* npc = store.get<ESM::NPC>().search(placed.base);
            if (!npc || npc->mScript.empty() || npc->mScript == sharedScript)
                continue;
            const auto groupIt = npcsByScript.find(npc->mScript);
            if (groupIt == npcsByScript.end() || groupIt->second.size() != 1)
                continue; // Personal encounter stories require a unique bound placement.
            const auto* primaryRecord = store.get<ESM::Script>().search(npc->mScript);
            if (!primaryRecord) continue;
            ++result.scannedScripts;
            if (validateDisableEncounter && !validateDisableEncounter(placed.cell, placed.placement))
            {
                ++result.rejectedScripts;
                continue;
            }

            const auto bankRecords = discoverCompanionScripts(store, *primaryRecord, PersonalScripts::MaximumScriptsPerBank);
            std::vector<ESM::RefId> discoveredGlobals;
            std::vector<ESM::RefId> discoveredJournals;
            std::vector<ESM::RefId> discoveredItems;
            std::vector<ESM::RefId> discoveredForeign;
            for (const auto& sc : bankRecords)
            {
                const auto analysis = analyzeScriptText(store, sc.mScriptText);
                for (const auto& g : analysis.globals) appendUnique(discoveredGlobals, g, MWScript::WorldScript::MaximumGlobals);
                for (const auto& j : analysis.journals) appendUnique(discoveredJournals, j, MWScript::DialogueState::MaximumRecords);
                for (const auto& it : analysis.items) appendUnique(discoveredItems, it, 64);
                for (const auto& f : analysis.foreignRefs)
                    if (f != placed.base && (boundNpcBases.contains(f) || boundContainerBases.contains(f)))
                        appendUnique(discoveredForeign, f, 62);
            }

            // Collect candidate Topic records where this NPC has authored INFO lines.
            std::vector<const ESM::Dialogue*> candidateTopics;
            for (const auto& dial : store.get<ESM::Dialogue>())
            {
                if (dial.mType != ESM::Dialogue::Topic) continue;
                const bool hasActorInfo = std::ranges::any_of(dial.mInfo, [&](const auto& info) {
                    return info.mActor == placed.base;
                });
                if (!hasActorInfo) continue;
                candidateTopics.push_back(&dial);
                for (const auto& info : dial.mInfo)
                {
                    if (info.mActor != placed.base) continue;
                    const auto resAnalysis = analyzeScriptText(store, info.mResultScript);
                    for (const auto& g : resAnalysis.globals)
                        appendUnique(discoveredGlobals, g, MWScript::WorldScript::MaximumGlobals);
                    for (const auto& j : resAnalysis.journals)
                        appendUnique(discoveredJournals, j, MWScript::DialogueState::MaximumRecords);
                    for (const auto& it : resAnalysis.items)
                        appendUnique(discoveredItems, it, 64);
                    for (const auto& f : resAnalysis.foreignRefs)
                        if (f != placed.base && (boundNpcBases.contains(f) || boundContainerBases.contains(f)))
                            appendUnique(discoveredForeign, f, 62);
                    for (const auto& sel : info.mSelects)
                    {
                        if (sel.mFunction == ESM::DialogueCondition::Function_Journal)
                        {
                            const auto jid = ESM::RefId::stringRefId(sel.mVariable);
                            if (const auto* jd = store.get<ESM::Dialogue>().search(jid);
                                jd && jd->mType == ESM::Dialogue::Journal)
                                appendUnique(discoveredJournals, jd->mId, MWScript::DialogueState::MaximumRecords);
                        }
                        else if (sel.mFunction == ESM::DialogueCondition::Function_Item)
                        {
                            const auto itemId = ESM::RefId::stringRefId(sel.mVariable);
                            if (isSupportedInventoryItem(store, itemId))
                                appendUnique(discoveredItems, itemId, 64);
                        }
                        else if (sel.mFunction == ESM::DialogueCondition::Function_Global)
                        {
                            const auto gid = ESM::RefId::stringRefId(sel.mVariable);
                            if (const auto* g = store.get<ESM::Global>().search(gid); g && !isCalendarGlobal(g->mId))
                                appendUnique(discoveredGlobals, g->mId, MWScript::WorldScript::MaximumGlobals);
                        }
                    }
                }
            }

            // Capability Gate #1: compile primary + companion bank through OpenMW WorldScript.
            std::shared_ptr<const SharedWorldScript> primaryProgram;
            std::vector<PersonalScripts::Definition::Member> members;
            try
            {
                const auto globals = resolveGlobals(discoveredGlobals);
                primaryProgram = std::make_shared<const SharedWorldScript>(
                    bankRecords.front(), globals, contentFingerprint, crypto, bankRecords, placed.base, true, discoveredForeign);
                for (size_t i = 1; i < bankRecords.size(); ++i)
                {
                    members.push_back({std::make_shared<const SharedWorldScript>(
                        bankRecords[i], globals, contentFingerprint, crypto, bankRecords, placed.base, true, discoveredForeign), false});
                }
            }
            catch (const std::exception& error)
            {
                ++result.rejectedScripts;
                Log(Debug::Info) << "Content admission skipped NPC script " << primaryRecord->mId
                                 << " (" << placed.base << "): " << error.what();
                continue;
            }

            // Capability Gate #2: filter & compile candidate Topics and Journals cleanly.
            std::vector<ESM::Dialogue> admittedDialogues;
            size_t totalInfos = 0;
            // Reserve budget for referenced Journal records first.
            std::vector<ESM::Dialogue> journalRecords;
            size_t journalInfos = 0;
            for (const auto& jid : discoveredJournals)
            {
                if (journalRecords.size() >= MWScript::DialogueState::MaximumRecords) break;
                const auto* jd = store.get<ESM::Dialogue>().search(jid);
                if (!jd || jd->mType != ESM::Dialogue::Journal) continue;
                if (journalInfos + jd->mInfo.size() > MWScript::DialogueState::MaximumInfos) continue;
                if (!std::ranges::all_of(jd->mInfo, [](const auto& info) { return validInfoBounds(info, false); }))
                    continue;
                journalInfos += jd->mInfo.size();
                journalRecords.push_back(*jd);
            }
            totalInfos += journalInfos;

            for (const auto* topic : candidateTopics)
            {
                if (admittedDialogues.size() + journalRecords.size() >= MWScript::DialogueState::MaximumRecords)
                    break;
                ESM::Dialogue filtered;
                filtered.blank();
                filtered.mId = topic->mId;
                filtered.mStringId = topic->mStringId;
                filtered.mType = topic->mType;
                bool topicSupported = true;
                for (const auto& info : topic->mInfo)
                {
                    const bool forOwner = info.mActor == placed.base;
                    const bool forBoundGuest = !info.mActor.empty() && info.mActor != placed.base
                        && boundNpcBases.contains(info.mActor)
                        && !discoveredJournals.empty()
                        && std::ranges::any_of(discoveredJournals, [&](const auto& jid) {
                            const auto text = jid.getRefIdString();
                            return info.mResultScript.find(text) != std::string::npos
                                || std::ranges::any_of(info.mSelects, [&](const auto& sel) {
                                    return Misc::StringUtils::ciEqual(sel.mVariable, text);
                                });
                        });
                    if (!forOwner && !forBoundGuest) continue;
                    if (!validInfoBounds(info, true)) { topicSupported = false; break; }
                    try
                    {
                        const bool physical = forOwner;
                        (void)primaryProgram->compileResult(info.mResultScript, physical,
                            physical ? placed.base : ESM::RefId{}, false, physical, physical);
                    }
                    catch (const std::exception&)
                    {
                        topicSupported = false;
                        break;
                    }
                    filtered.mInfo.push_back(info);
                }
                if (!topicSupported || filtered.mInfo.empty()) continue;
                if (totalInfos + filtered.mInfo.size() > MWScript::DialogueState::MaximumInfos) continue;
                totalInfos += filtered.mInfo.size();
                admittedDialogues.push_back(std::move(filtered));
            }
            for (auto& jd : journalRecords)
                admittedDialogues.push_back(std::move(jd));

            if (admittedDialogues.empty())
            {
                ++result.rejectedScripts;
                continue;
            }

            const uint64_t storyId = allocateStoryId();
            for (const auto& itemId : discoveredItems)
            {
                const auto srcIt = itemSources.find(itemId);
                if (srcIt == itemSources.end() || srcIt->second.size() != 1) continue;
                const auto& loc = srcIt->second.front();
                const bool duplicate = std::ranges::any_of(result.acquisitions, [&](const auto& existing) {
                    return existing.container == loc.container && existing.item == itemId;
                });
                if (!duplicate)
                    result.acquisitions.push_back({storyId, loc.container, itemId, loc.count});
            }

            result.stories.push_back(AdmittedStory{
                storyId, placed.placement, placed.base, placed.cell, false,
                std::move(primaryProgram), std::move(members),
                std::move(discoveredGlobals), std::move(admittedDialogues),
                std::move(discoveredForeign)});
        }

        // 2. Discover & capability-gate scripted container activations (OnActivate).
        for (const auto& placed : sortedContainers)
        {
            if (result.stories.size() >= PersonalScripts::MaximumStories) break;
            const auto* cont = store.get<ESM::Container>().search(placed.base);
            if (!cont || cont->mScript.empty() || cont->mScript == sharedScript
                || !cont->mInventory.mList.empty() || placed.locked || placed.trapped || placed.keyed)
                continue;
            const auto groupIt = containersByScript.find(cont->mScript);
            if (groupIt == containersByScript.end() || groupIt->second.size() != 1)
                continue;
            const auto* scriptRecord = store.get<ESM::Script>().search(cont->mScript);
            if (!scriptRecord) continue;
            const auto analysis = analyzeScriptText(store, scriptRecord->mScriptText);
            if (!analysis.hasOnActivate || analysis.journals.empty()) continue;
            ++result.scannedScripts;

            std::shared_ptr<const SharedWorldScript> program;
            try
            {
                const auto globals = resolveGlobals(analysis.globals);
                program = std::make_shared<const SharedWorldScript>(
                    *scriptRecord, globals, contentFingerprint, crypto,
                    std::span<const ESM::Script>(scriptRecord, 1), placed.base, false);
            }
            catch (const std::exception& error)
            {
                ++result.rejectedScripts;
                Log(Debug::Info) << "Content admission skipped container script " << scriptRecord->mId
                                 << " (" << placed.base << "): " << error.what();
                continue;
            }

            std::vector<ESM::Dialogue> journals;
            size_t totalInfos = 0;
            for (const auto& jid : analysis.journals)
            {
                if (journals.size() >= MWScript::DialogueState::MaximumRecords) break;
                const auto* jd = store.get<ESM::Dialogue>().search(jid);
                if (!jd || jd->mType != ESM::Dialogue::Journal) continue;
                if (totalInfos + jd->mInfo.size() > MWScript::DialogueState::MaximumInfos) continue;
                if (!std::ranges::all_of(jd->mInfo, [](const auto& info) { return validInfoBounds(info, false); }))
                    continue;
                totalInfos += jd->mInfo.size();
                journals.push_back(*jd);
            }
            if (journals.empty())
            {
                ++result.rejectedScripts;
                continue;
            }

            const uint64_t storyId = allocateStoryId();
            result.scriptedContainerPlacements.push_back(placed.placement);
            result.stories.push_back(AdmittedStory{
                storyId, placed.placement, placed.base, placed.cell, true,
                std::move(program), {}, analysis.globals, std::move(journals), {}});
        }

        return result;
    }
}
