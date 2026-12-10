#include "content_admission.hpp"

#include <apps/openmw/mwdialogue/filter.hpp>
#include <apps/openmw/mwworld/globals.hpp>
#include <apps/openmw/mwworld/inventoryrecordid.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <apps/openmw/mwworld/placedrefid.hpp>
#include <components/debug/debuglog.hpp>
#include <components/esm3/loadacti.hpp>
#include <components/esm3/loadcell.hpp>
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
                    while (i < line.size() && isIdentChar(static_cast<unsigned char>(line[i])))
                    {
                        if (line[i] == '-' && i + 1 < line.size() && line[i + 1] == '>') break;
                        ++i;
                    }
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
                            {
                                appendUnique(analysis.companions, sc->mId, PersonalScripts::MaximumScriptsPerBank);
                                if (Misc::StringUtils::ciEqual(tok.text, "startscript"))
                                    appendUnique(analysis.startedCompanions, sc->mId, PersonalScripts::MaximumScriptsPerBank);
                            }
                            continue;
                        }
                        if (Misc::StringUtils::ciEqual(tok.text, "journal")
                            || Misc::StringUtils::ciEqual(tok.text, "setjournalindex"))
                        {
                            if (const auto* dial = dialogues.search(nextId); dial && dial->mType == ESM::Dialogue::Journal)
                            {
                                appendUnique(analysis.journals, dial->mId, MWScript::DialogueState::MaximumRecords);
                                appendUnique(analysis.writtenJournals, dial->mId, MWScript::DialogueState::MaximumRecords);
                            }
                            continue;
                        }
                        if (Misc::StringUtils::ciEqual(tok.text, "getjournalindex"))
                        {
                            if (const auto* dial = dialogues.search(nextId); dial && dial->mType == ESM::Dialogue::Journal)
                                appendUnique(analysis.journals, dial->mId, MWScript::DialogueState::MaximumRecords);
                            continue;
                        }
                        if (Misc::StringUtils::ciEqual(tok.text, "addtopic"))
                        {
                            if (const auto* dial = dialogues.search(nextId); dial && dial->mType == ESM::Dialogue::Topic)
                                appendUnique(analysis.addedTopics, dial->mId, MWScript::DialogueState::MaximumRecords);
                            continue;
                        }
                        if (Misc::StringUtils::ciEqual(tok.text, "getitemcount")
                            || Misc::StringUtils::ciEqual(tok.text, "additem")
                            || Misc::StringUtils::ciEqual(tok.text, "removeitem"))
                        {
                            const bool foreignTargetOp = i >= 2 && tokens[i - 1].arrow
                                && !Misc::StringUtils::ciEqual(tokens[i - 2].text, "player");
                            if (!foreignTargetOp && isSupportedInventoryItem(store, nextId))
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
        std::set<ESM::RefId> executable{primary.mId};
        for (size_t idx = 0; idx < bank.size() && bank.size() < maxScripts; ++idx)
        {
            if (!executable.contains(bank[idx].mId)) continue;
            const auto analysis = analyzeScriptText(store, bank[idx].mScriptText);
            for (const auto& startedId : analysis.startedCompanions)
                executable.insert(startedId);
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
        std::span<const uint64_t> reservedStoryIds,
        std::span<const BoundActivatorPlacement> activators,
        bool openWorld)
    {
        AdmittedContentStories result;
        std::set<uint64_t> usedStoryIds(reservedStoryIds.begin(), reservedStoryIds.end());
        usedStoryIds.insert(StockDialogueStory);
        const auto allocateStoryId = [&](uint64_t placement, const ESM::RefId& scriptId) {
            uint64_t hash = 14695981039346656037ull;
            uint64_t p = placement;
            for (int b = 0; b < 8; ++b, p >>= 8)
                hash = (hash ^ (p & 0xffu)) * 1099511628211ull;
            for (unsigned char c : scriptId.serializeText())
            {
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                hash = (hash ^ c) * 1099511628211ull;
            }
            uint64_t candidate = (hash & 0x3fffffffffffffffull) | 0x4000000000000000ull;
            if (candidate < storyIdBase) candidate = storyIdBase;
            while (!candidate || candidate == StockDialogueStory || usedStoryIds.contains(candidate))
                ++candidate;
            usedStoryIds.insert(candidate);
            return candidate;
        };

        // Pre-index authored non-currency container & authored-corpse stacks across bound cells.
        struct StackLocation { uint64_t container = 0; int count = 0; };
        std::map<ESM::RefId, std::vector<StackLocation>> itemSources;
        std::set<std::string> boundCellNames;
        const auto recordCellName = [&](const ESM::RefId& cellId) {
            if (const auto* cell = store.get<ESM::Cell>().search(cellId); cell && !cell->mName.empty())
                boundCellNames.insert(Misc::StringUtils::lowerCase(cell->mName));
        };
        for (const auto& placed : containers)
        {
            recordCellName(placed.cell);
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
        std::set<ESM::RefId> boundLivingNpcBases;
        std::map<ESM::RefId, std::vector<const BoundNpcPlacement*>> npcsByScript;
        std::map<ESM::RefId, std::vector<const BoundNpcPlacement*>> corpsesByScript;
        std::map<std::pair<ESM::RefId, ESM::RefId>, size_t> cellNpcsByScript;
        std::map<std::pair<ESM::RefId, ESM::RefId>, size_t> cellCorpsesByScript;
        for (const auto& placed : sortedNpcs)
        {
            recordCellName(placed.cell);
            boundNpcBases.insert(placed.base);
            const auto* npc = store.get<ESM::NPC>().search(placed.base);
            if (!npc) continue;
            const bool isCorpse = placed.initialCorpse
                || (npc->mNpdtType != ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS && npc->mNpdt.mHealth <= 0);
            if (!isCorpse)
                boundLivingNpcBases.insert(placed.base);
            else
            {
                for (const auto& item : npc->mInventory.mList)
                {
                    if (item.mCount <= 0 || item.mCount > 100) continue;
                    const auto itemId = item.mItem;
                    if (!isSupportedInventoryItem(store, itemId)) continue;
                    itemSources[itemId].push_back({placed.placement, item.mCount});
                }
            }
            if (npc->mScript.empty() || npc->mScript == sharedScript)
                continue;
            if (isCorpse)
            {
                corpsesByScript[npc->mScript].push_back(&placed);
                ++cellCorpsesByScript[{placed.cell, npc->mScript}];
            }
            else
            {
                npcsByScript[npc->mScript].push_back(&placed);
                ++cellNpcsByScript[{placed.cell, npc->mScript}];
            }
        }

        std::vector<BoundContainerPlacement> sortedContainers(containers.begin(), containers.end());
        std::ranges::sort(sortedContainers, {}, &BoundContainerPlacement::placement);
        std::set<ESM::RefId> boundContainerBases;
        std::map<ESM::RefId, std::vector<const BoundContainerPlacement*>> containersByScript;
        std::map<std::pair<ESM::RefId, ESM::RefId>, size_t> cellContainersByScript;
        std::map<ESM::RefId, const BoundContainerPlacement*> boundContainerByBase;
        for (const auto& placed : sortedContainers)
        {
            boundContainerBases.insert(placed.base);
            const auto* cont = store.get<ESM::Container>().search(placed.base);
            if (!cont || cont->mScript.empty() || cont->mScript == sharedScript
                || !cont->mInventory.mList.empty() || placed.locked || placed.trapped || placed.keyed)
                continue;
            containersByScript[cont->mScript].push_back(&placed);
            ++cellContainersByScript[{placed.cell, cont->mScript}];
            boundContainerByBase.emplace(placed.base, &placed);
        }

        std::vector<BoundActivatorPlacement> sortedActivators(activators.begin(), activators.end());
        std::ranges::sort(sortedActivators, {}, &BoundActivatorPlacement::placement);
        std::map<ESM::RefId, std::vector<const BoundActivatorPlacement*>> activatorsByScript;
        std::map<std::pair<ESM::RefId, ESM::RefId>, size_t> cellActivatorsByScript;
        for (const auto& placed : sortedActivators)
        {
            recordCellName(placed.cell);
            const auto* act = store.get<ESM::Activator>().search(placed.base);
            if (!act || act->mScript.empty() || act->mScript == sharedScript)
                continue;
            activatorsByScript[act->mScript].push_back(&placed);
            ++cellActivatorsByScript[{placed.cell, act->mScript}];
        }

        // In open-world mode, story compilation and SharedWorldScript identities must be
        // invariant to whichever subset of cells happens to be loaded at startup or restart.
        // Precompute ESM-store-wide script uniqueness, linked container candidates, and
        // activator/corpse claimed journals deterministically from `store`.
        std::map<ESM::RefId, size_t> storeLivingNpcsByScript;
        std::map<ESM::RefId, size_t> storeCorpsesByScript;
        std::map<ESM::RefId, size_t> storeContainersByScript;
        std::map<ESM::RefId, size_t> storeActivatorsByScript;
        std::vector<const ESM::Container*> storeLinkedContainerCandidates;
        std::set<ESM::RefId> storeClaimedJournals;
        std::set<ESM::RefId> storeMergedContainerBases;
        if (openWorld)
        {
            for (const auto& npc : store.get<ESM::NPC>())
            {
                if (npc.mScript.empty() || npc.mScript == sharedScript) continue;
                const bool isCorpse = npc.mNpdtType != ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS && npc.mNpdt.mHealth <= 0;
                if (isCorpse) ++storeCorpsesByScript[npc.mScript];
                else ++storeLivingNpcsByScript[npc.mScript];
            }
            for (const auto& cont : store.get<ESM::Container>())
            {
                if (cont.mScript.empty() || cont.mScript == sharedScript || !cont.mInventory.mList.empty()) continue;
                ++storeContainersByScript[cont.mScript];
                storeLinkedContainerCandidates.push_back(&cont);
            }
            std::sort(storeLinkedContainerCandidates.begin(), storeLinkedContainerCandidates.end(),
                [](const ESM::Container* a, const ESM::Container* b) { return a->mId < b->mId; });
            for (const auto& act : store.get<ESM::Activator>())
            {
                if (act.mScript.empty() || act.mScript == sharedScript) continue;
                ++storeActivatorsByScript[act.mScript];
            }
            std::set<ESM::RefId> storeActivatorGlobals;
            std::set<ESM::RefId> storeActivatorJournals;
            for (const auto& act : store.get<ESM::Activator>())
            {
                if (act.mScript.empty() || act.mScript == sharedScript) continue;
                if (storeActivatorsByScript[act.mScript] != 1) continue;
                const auto* sc = store.get<ESM::Script>().search(act.mScript);
                if (!sc) continue;
                const auto a = analyzeScriptText(store, sc->mScriptText);
                if (a.journals.empty()) continue;
                for (const auto& j : a.journals)
                {
                    storeClaimedJournals.insert(j);
                    storeActivatorJournals.insert(j);
                }
                for (const auto& g : a.globals) storeActivatorGlobals.insert(g);
            }
            for (const auto* cont : storeLinkedContainerCandidates)
            {
                if (storeContainersByScript[cont->mScript] != 1) continue;
                const auto* sc = store.get<ESM::Script>().search(cont->mScript);
                if (!sc) continue;
                const auto ca = analyzeScriptText(store, sc->mScriptText);
                if (!ca.hasOnActivate || ca.journals.empty()) continue;
                const bool sharesJournal = std::ranges::any_of(ca.journals, [&](const auto& j) {
                    return storeActivatorJournals.contains(j);
                });
                const bool sharesGlobal = std::ranges::any_of(ca.globals, [&](const auto& g) {
                    return storeActivatorGlobals.contains(g);
                });
                if (sharesJournal || sharesGlobal)
                    storeMergedContainerBases.insert(cont->mId);
            }
            for (const auto& npc : store.get<ESM::NPC>())
            {
                if (npc.mScript.empty() || npc.mScript == sharedScript) continue;
                const bool isCorpse = npc.mNpdtType != ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS && npc.mNpdt.mHealth <= 0;
                if (!isCorpse || storeCorpsesByScript[npc.mScript] != 1) continue;
                const auto* sc = store.get<ESM::Script>().search(npc.mScript);
                if (!sc) continue;
                const auto a = analyzeScriptText(store, sc->mScriptText);
                if (!a.hasOnActivate || a.journals.empty()) continue;
                for (const auto& j : (a.writtenJournals.empty() ? a.journals : a.writtenJournals))
                    storeClaimedJournals.insert(j);
            }
        }

        const auto isAdmittedForeign = [&](const ESM::RefId& ref) -> bool {
            if (openWorld)
                return store.get<ESM::NPC>().search(ref) != nullptr
                    || store.get<ESM::Container>().search(ref) != nullptr;
            return boundNpcBases.contains(ref) || boundContainerBases.contains(ref);
        };

        const auto isAdmittedGuest = [&](const ESM::RefId& actorId) -> bool {
            if (actorId.empty()) return false;
            if (!openWorld) return boundLivingNpcBases.contains(actorId);
            const auto* npc = store.get<ESM::NPC>().search(actorId);
            return npc != nullptr
                && (npc->mNpdtType == ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS || npc->mNpdt.mHealth > 0);
        };

        const auto isAdmittedCell = [&](const ESM::RefId& cellId) -> bool {
            if (cellId.empty()) return false;
            if (!openWorld) return boundCellNames.contains(Misc::StringUtils::lowerCase(cellId.getRefIdString()));
            return true;
        };

        const auto resolveGlobals = [&](std::span<const ESM::RefId> ids) {
            std::vector<ESM::Global> out;
            out.reserve(ids.size());
            for (const auto& id : ids)
                if (const auto* glob = store.get<ESM::Global>().search(id))
                    out.push_back(*glob);
            return out;
        };

        const auto infoReferencesAnyJournal = [&](const ESM::DialInfo& info, std::span<const ESM::RefId> jids) {
            if (jids.empty()) return false;
            for (const auto& sel : info.mSelects)
            {
                if (sel.mFunction != ESM::DialogueCondition::Function_Journal) continue;
                const auto jid = ESM::RefId::stringRefId(sel.mVariable);
                if (std::ranges::find(jids, jid) != jids.end()) return true;
            }
            const auto res = analyzeScriptText(store, info.mResultScript);
            for (const auto& jid : res.journals)
                if (std::ranges::find(jids, jid) != jids.end()) return true;
            return false;
        };

        const auto infoWritesAnyJournal = [&](const ESM::DialInfo& info, std::span<const ESM::RefId> jids) {
            if (jids.empty()) return false;
            const auto res = analyzeScriptText(store, info.mResultScript);
            for (const auto& jid : res.writtenJournals)
                if (std::ranges::find(jids, jid) != jids.end()) return true;
            return false;
        };

        const auto absorbInfoMetadata = [&](const ESM::DialInfo& info, const ESM::RefId& ownerBase,
            std::vector<ESM::RefId>& discoveredGlobals, std::vector<ESM::RefId>& discoveredJournals,
            std::vector<ESM::RefId>& discoveredItems, std::vector<ESM::RefId>& discoveredForeign,
            std::vector<ESM::RefId>& discoveredAddedTopics) {
            const auto resAnalysis = analyzeScriptText(store, info.mResultScript);
            for (const auto& g : resAnalysis.globals)
                appendUnique(discoveredGlobals, g, MWScript::WorldScript::MaximumGlobals);
            for (const auto& j : resAnalysis.journals)
                appendUnique(discoveredJournals, j, MWScript::DialogueState::MaximumRecords);
            for (const auto& t : resAnalysis.addedTopics)
                appendUnique(discoveredAddedTopics, t, MWScript::DialogueState::MaximumRecords);
            for (const auto& it : resAnalysis.items)
                appendUnique(discoveredItems, it, 64);
            for (const auto& f : resAnalysis.foreignRefs)
                if (f != ownerBase && isAdmittedForeign(f))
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
        };

        const auto recordAcquisitions = [&](uint64_t storyId, std::span<const ESM::RefId> discoveredItems) {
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
        };

        const auto collectCandidateTopics = [&](const ESM::RefId& ownerBase, bool isLivingOwner,
            std::span<const ESM::RefId> ownedJournals, const std::set<ESM::RefId>& claimedJournals,
            std::vector<ESM::RefId>& discoveredGlobals, std::vector<ESM::RefId>& discoveredJournals,
            std::vector<ESM::RefId>& discoveredItems, std::vector<ESM::RefId>& discoveredForeign,
            std::vector<ESM::RefId>& discoveredAddedTopics) {
            std::vector<const ESM::Dialogue*> candidateTopics;
            const auto addCandidate = [&](const ESM::Dialogue* dial) {
                if (std::ranges::find(candidateTopics, dial) == candidateTopics.end())
                    candidateTopics.push_back(dial);
            };
            for (int round = 0; round < 2; ++round)
            {
                for (const auto& dial : store.get<ESM::Dialogue>())
                {
                    if (dial.mType != ESM::Dialogue::Topic) continue;
                    const bool isAddedTopic = std::ranges::find(discoveredAddedTopics, dial.mId) != discoveredAddedTopics.end();
                    bool match = isAddedTopic;
                    for (const auto& info : dial.mInfo)
                    {
                        const bool isOwnerInfo = isLivingOwner && info.mActor == ownerBase;
                        if (isOwnerInfo)
                        {
                            // Skip owner bystander lines that only reference a journal already owned by another story.
                            bool onlyExternalClaimed = false;
                            if (!claimedJournals.empty())
                            {
                                bool hasAnyJournal = false;
                                bool allClaimed = true;
                                for (const auto& sel : info.mSelects)
                                    if (sel.mFunction == ESM::DialogueCondition::Function_Journal)
                                    {
                                        hasAnyJournal = true;
                                        const auto jid = ESM::RefId::stringRefId(sel.mVariable);
                                        if (!claimedJournals.contains(jid)
                                            || std::ranges::find(ownedJournals, jid) != ownedJournals.end())
                                            allClaimed = false;
                                    }
                                onlyExternalClaimed = hasAnyJournal && allClaimed;
                            }
                            if (!onlyExternalClaimed)
                            {
                                match = true;
                                absorbInfoMetadata(info, ownerBase, discoveredGlobals, discoveredJournals,
                                    discoveredItems, discoveredForeign, discoveredAddedTopics);
                            }
                        }
                        else if (!ownedJournals.empty())
                        {
                            const bool isBoundGuest = isAdmittedGuest(info.mActor);
                            const bool isBoundCell = info.mActor.empty() && isAdmittedCell(info.mCell);
                            if ((isBoundGuest || isBoundCell) && infoWritesAnyJournal(info, ownedJournals))
                            {
                                match = true;
                                absorbInfoMetadata(info, ownerBase, discoveredGlobals, discoveredJournals,
                                    discoveredItems, discoveredForeign, discoveredAddedTopics);
                            }
                        }
                    }
                    if (match)
                    {
                        addCandidate(&dial);
                        // Also absorb metadata from any other matching bound-guest / bound-cell INFOs on this topic.
                        for (const auto& info : dial.mInfo)
                        {
                            const bool isBoundGuest = info.mActor != ownerBase && isAdmittedGuest(info.mActor);
                            const bool isBoundCell = info.mActor.empty() && isAdmittedCell(info.mCell);
                            if ((isBoundGuest || isBoundCell)
                                && (isAddedTopic || infoReferencesAnyJournal(info, ownedJournals)))
                                absorbInfoMetadata(info, ownerBase, discoveredGlobals, discoveredJournals,
                                    discoveredItems, discoveredForeign, discoveredAddedTopics);
                        }
                    }
                }
            }
            return candidateTopics;
        };

        const auto compileAdmittedDialogues = [&](const SharedWorldScript& primaryProgram,
            const ESM::RefId& ownerBase, bool isLivingOwner,
            std::span<const ESM::RefId> ownedJournals,
            std::span<const ESM::RefId> bankJournals,
            std::span<const ESM::RefId> discoveredAddedTopics,
            std::span<const ESM::Dialogue* const> candidateTopics,
            std::vector<ESM::RefId>& outInitialTopics) {
            std::vector<ESM::Dialogue> admittedTopics;
            std::vector<ESM::RefId> neededJournals(bankJournals.begin(), bankJournals.end());
            size_t topicInfos = 0;

            for (const auto* topic : candidateTopics)
            {
                if (admittedTopics.size() >= MWScript::DialogueState::MaximumRecords)
                    break;
                const bool isAddedTopic = std::ranges::find(discoveredAddedTopics, topic->mId) != discoveredAddedTopics.end();
                ESM::Dialogue filtered;
                filtered.blank();
                filtered.mId = topic->mId;
                filtered.mStringId = topic->mStringId;
                filtered.mType = topic->mType;
                bool topicSupported = true;
                for (const auto& info : topic->mInfo)
                {
                    const bool forOwner = isLivingOwner && info.mActor == ownerBase;
                    const bool forBoundGuest = info.mActor != ownerBase && isAdmittedGuest(info.mActor)
                        && (isAddedTopic || infoReferencesAnyJournal(info, ownedJournals));
                    const bool forBoundCell = info.mActor.empty() && isAdmittedCell(info.mCell)
                        && infoReferencesAnyJournal(info, ownedJournals);
                    if (!forOwner && !forBoundGuest && !forBoundCell) continue;
                    if (!validInfoBounds(info, true)) { topicSupported = false; break; }
                    try
                    {
                        const ESM::RefId ref = forOwner ? ownerBase
                            : (!info.mActor.empty() ? info.mActor : ownerBase);
                        (void)primaryProgram.compileResult(info.mResultScript, true, ref, false, forOwner, true);
                    }
                    catch (const std::exception&)
                    {
                        topicSupported = false;
                        break;
                    }
                    filtered.mInfo.push_back(info);
                }
                if (!topicSupported || filtered.mInfo.empty()) continue;
                if (topicInfos + filtered.mInfo.size() > MWScript::DialogueState::MaximumInfos) continue;
                topicInfos += filtered.mInfo.size();
                for (const auto& info : filtered.mInfo)
                {
                    const auto res = analyzeScriptText(store, info.mResultScript);
                    for (const auto& j : res.journals)
                        appendUnique(neededJournals, j, MWScript::DialogueState::MaximumRecords);
                    for (const auto& sel : info.mSelects)
                        if (sel.mFunction == ESM::DialogueCondition::Function_Journal)
                            if (const auto* jd = store.get<ESM::Dialogue>().search(ESM::RefId::stringRefId(sel.mVariable));
                                jd && jd->mType == ESM::Dialogue::Journal)
                                appendUnique(neededJournals, jd->mId, MWScript::DialogueState::MaximumRecords);
                }
                if (!isAddedTopic)
                    appendUnique(outInitialTopics, filtered.mId, MWScript::DialogueState::MaximumRecords);
                admittedTopics.push_back(std::move(filtered));
            }

            std::vector<ESM::Dialogue> journalRecords;
            size_t journalInfos = 0;
            for (const auto& jid : neededJournals)
            {
                if (admittedTopics.size() + journalRecords.size() >= MWScript::DialogueState::MaximumRecords) break;
                const auto* jd = store.get<ESM::Dialogue>().search(jid);
                if (!jd || jd->mType != ESM::Dialogue::Journal) continue;
                if (topicInfos + journalInfos + jd->mInfo.size() > MWScript::DialogueState::MaximumInfos) continue;
                if (!std::ranges::all_of(jd->mInfo, [](const auto& info) { return validInfoBounds(info, false); }))
                    continue;
                journalInfos += jd->mInfo.size();
                journalRecords.push_back(*jd);
            }
            std::vector<ESM::Dialogue> admittedDialogues = std::move(admittedTopics);
            for (auto& jd : journalRecords)
                admittedDialogues.push_back(std::move(jd));
            return admittedDialogues;
        };

        std::set<ESM::RefId> claimedJournals = openWorld ? storeClaimedJournals : std::set<ESM::RefId>{};
        std::set<uint64_t> mergedContainers;

        // 1. Discover & capability-gate scripted ESM::Activator stories (merging linked OnActivate containers).
        for (const auto& placed : sortedActivators)
        {
            if (result.stories.size() >= PersonalScripts::MaximumStories) break;
            const auto* act = store.get<ESM::Activator>().search(placed.base);
            if (!act || act->mScript.empty() || act->mScript == sharedScript) continue;
            if (openWorld)
            {
                if (storeActivatorsByScript[act->mScript] != 1
                    || cellActivatorsByScript[{placed.cell, act->mScript}] != 1)
                    continue;
            }
            else
            {
                const auto groupIt = activatorsByScript.find(act->mScript);
                if (groupIt == activatorsByScript.end() || groupIt->second.size() != 1) continue;
            }
            const auto* primaryRecord = store.get<ESM::Script>().search(act->mScript);
            if (!primaryRecord) continue;
            const auto primaryAnalysis = analyzeScriptText(store, primaryRecord->mScriptText);
            if (primaryAnalysis.journals.empty()) continue;
            ++result.scannedScripts;

            auto bankRecords = discoverCompanionScripts(store, *primaryRecord, PersonalScripts::MaximumScriptsPerBank);
            std::set<ESM::RefId> executableScripts{primaryRecord->mId};
            std::vector<ESM::RefId> discoveredGlobals;
            std::vector<ESM::RefId> discoveredJournals;
            std::vector<ESM::RefId> ownedJournals;
            std::vector<ESM::RefId> discoveredItems;
            std::vector<ESM::RefId> discoveredForeign;
            std::vector<ESM::RefId> discoveredAddedTopics;
            for (const auto& sc : bankRecords)
            {
                if (!executableScripts.contains(sc.mId)) continue;
                const auto analysis = analyzeScriptText(store, sc.mScriptText);
                for (const auto& s : analysis.startedCompanions) executableScripts.insert(s);
                for (const auto& g : analysis.globals) appendUnique(discoveredGlobals, g, MWScript::WorldScript::MaximumGlobals);
                for (const auto& j : analysis.journals) appendUnique(discoveredJournals, j, MWScript::DialogueState::MaximumRecords);
                for (const auto& j : analysis.writtenJournals) appendUnique(ownedJournals, j, MWScript::DialogueState::MaximumRecords);
                for (const auto& t : analysis.addedTopics) appendUnique(discoveredAddedTopics, t, MWScript::DialogueState::MaximumRecords);
                for (const auto& it : analysis.items) appendUnique(discoveredItems, it, 64);
                for (const auto& f : analysis.foreignRefs)
                    if (f != placed.base && isAdmittedForeign(f))
                        appendUnique(discoveredForeign, f, 62);
            }

            // Merge any OnActivate container scripts that share a journal or global with this activator story.
            struct LinkedContainerMember
            {
                size_t bankIndex = 0;
                ESM::RefId base;
                std::optional<uint64_t> placement;
            };
            std::vector<LinkedContainerMember> linkedMembers;
            const auto tryMergeContainer = [&](const ESM::Container* cont, std::optional<uint64_t> placement) {
                if (bankRecords.size() >= PersonalScripts::MaximumScriptsPerBank) return;
                if (!cont || cont->mScript.empty() || cont->mScript == sharedScript || !cont->mInventory.mList.empty())
                    return;
                const auto* contScript = store.get<ESM::Script>().search(cont->mScript);
                if (!contScript) return;
                const auto ca = analyzeScriptText(store, contScript->mScriptText);
                if (!ca.hasOnActivate || ca.journals.empty()) return;
                const bool sharesJournal = std::ranges::any_of(ca.journals, [&](const auto& j) {
                    return std::ranges::find(discoveredJournals, j) != discoveredJournals.end();
                });
                const bool sharesGlobal = std::ranges::any_of(ca.globals, [&](const auto& g) {
                    return std::ranges::find(discoveredGlobals, g) != discoveredGlobals.end();
                });
                if (!sharesJournal && !sharesGlobal) return;
                if (std::ranges::any_of(bankRecords, [&](const auto& existing) { return existing.mId == contScript->mId; }))
                    return;
                const size_t scriptIdx = bankRecords.size();
                bankRecords.push_back(*contScript);
                linkedMembers.push_back({scriptIdx, cont->mId, placement});
                for (const auto& g : ca.globals) appendUnique(discoveredGlobals, g, MWScript::WorldScript::MaximumGlobals);
                for (const auto& j : ca.journals) appendUnique(discoveredJournals, j, MWScript::DialogueState::MaximumRecords);
                for (const auto& j : ca.writtenJournals) appendUnique(ownedJournals, j, MWScript::DialogueState::MaximumRecords);
                for (const auto& t : ca.addedTopics) appendUnique(discoveredAddedTopics, t, MWScript::DialogueState::MaximumRecords);
                for (const auto& it : ca.items) appendUnique(discoveredItems, it, 64);
                appendUnique(discoveredForeign, cont->mId, 62);
            };
            if (openWorld)
            {
                for (const auto* cont : storeLinkedContainerCandidates)
                {
                    if (storeContainersByScript[cont->mScript] != 1) continue;
                    std::optional<uint64_t> placement;
                    if (const auto bit = boundContainerByBase.find(cont->mId); bit != boundContainerByBase.end())
                        placement = bit->second->placement;
                    tryMergeContainer(cont, placement);
                }
            }
            else
            {
                for (const auto& contPlaced : sortedContainers)
                {
                    if (mergedContainers.contains(contPlaced.placement)) continue;
                    const auto* cont = store.get<ESM::Container>().search(contPlaced.base);
                    if (!cont || contPlaced.locked || contPlaced.trapped || contPlaced.keyed) continue;
                    const auto cgIt = containersByScript.find(cont->mScript);
                    if (cgIt == containersByScript.end() || cgIt->second.size() != 1) continue;
                    tryMergeContainer(cont, contPlaced.placement);
                }
            }

            // If no journal was directly written by the activator/container scripts, treat its referenced journals as owned.
            if (ownedJournals.empty()) ownedJournals = discoveredJournals;

            const auto candidateTopics = collectCandidateTopics(placed.base, false, ownedJournals, claimedJournals,
                discoveredGlobals, discoveredJournals, discoveredItems, discoveredForeign, discoveredAddedTopics);

            std::shared_ptr<const SharedWorldScript> primaryProgram;
            std::vector<PersonalScripts::Definition::Member> members;
            std::vector<PersonalScripts::Definition::ScriptedActivation> linkedActivations;
            try
            {
                const auto globals = resolveGlobals(discoveredGlobals);
                primaryProgram = std::make_shared<const SharedWorldScript>(
                    bankRecords.front(), globals, contentFingerprint, crypto, bankRecords, placed.base, true, discoveredForeign);
                for (size_t i = 1; i < bankRecords.size(); ++i)
                {
                    const auto linkIt = std::ranges::find(linkedMembers, i, &LinkedContainerMember::bankIndex);
                    if (linkIt == linkedMembers.end() && !executableScripts.contains(bankRecords[i].mId))
                        continue;
                    const ESM::RefId memberSource = linkIt != linkedMembers.end() ? linkIt->base : placed.base;
                    const bool memberRunning = linkIt != linkedMembers.end();
                    try
                    {
                        members.push_back({std::make_shared<const SharedWorldScript>(
                            bankRecords[i], globals, contentFingerprint, crypto, bankRecords, memberSource,
                            linkIt == linkedMembers.end(), linkIt == linkedMembers.end()
                                ? std::span<const ESM::RefId>(discoveredForeign) : std::span<const ESM::RefId>{}), memberRunning});
                        if (linkIt != linkedMembers.end() && linkIt->placement)
                            linkedActivations.push_back({*linkIt->placement, linkIt->base, members.size()});
                    }
                    catch (const std::exception&)
                    {
                        if (linkIt != linkedMembers.end()) throw;
                    }
                }
            }
            catch (const std::exception& error)
            {
                ++result.rejectedScripts;
                Log(Debug::Info) << "Content admission skipped activator script " << primaryRecord->mId
                                 << " (" << placed.base << "): " << error.what();
                continue;
            }

            std::vector<ESM::RefId> initialTopics;
            auto admittedDialogues = compileAdmittedDialogues(*primaryProgram, placed.base, false,
                ownedJournals, discoveredJournals, discoveredAddedTopics, candidateTopics, initialTopics);
            if (admittedDialogues.empty())
            {
                ++result.rejectedScripts;
                continue;
            }

            const uint64_t storyId = allocateStoryId(placed.placement, primaryProgram->initial().runtime.script.mId);
            for (const auto& j : ownedJournals) claimedJournals.insert(j);
            for (const auto& la : linkedActivations)
            {
                mergedContainers.insert(la.reference);
                result.scriptedContainerPlacements.push_back(la.reference);
            }
            recordAcquisitions(storyId, discoveredItems);
            result.stories.push_back(AdmittedStory{
                storyId, placed.placement, placed.base, placed.cell, false, true,
                std::move(primaryProgram), std::move(members), std::move(linkedActivations),
                std::move(discoveredGlobals), std::move(admittedDialogues), std::move(initialTopics),
                std::move(discoveredForeign)});
        }

        // 2. Discover & capability-gate scripted living NPC stories.
        for (const auto& placed : sortedNpcs)
        {
            if (result.stories.size() >= PersonalScripts::MaximumStories) break;
            const auto* npc = store.get<ESM::NPC>().search(placed.base);
            if (!npc || npc->mScript.empty() || npc->mScript == sharedScript)
                continue;
            const bool isCorpse = placed.initialCorpse
                || (npc->mNpdtType != ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS && npc->mNpdt.mHealth <= 0);
            if (isCorpse) continue;
            if (openWorld)
            {
                if (storeLivingNpcsByScript[npc->mScript] != 1
                    || cellNpcsByScript[{placed.cell, npc->mScript}] != 1)
                    continue;
            }
            else
            {
                const auto groupIt = npcsByScript.find(npc->mScript);
                if (groupIt == npcsByScript.end() || groupIt->second.size() != 1)
                    continue; // Personal encounter stories require a unique bound placement.
            }
            const auto* primaryRecord = store.get<ESM::Script>().search(npc->mScript);
            if (!primaryRecord) continue;
            ++result.scannedScripts;
            if (validateDisableEncounter && !validateDisableEncounter(placed.cell, placed.placement))
            {
                ++result.rejectedScripts;
                continue;
            }

            const auto bankRecords = discoverCompanionScripts(store, *primaryRecord, PersonalScripts::MaximumScriptsPerBank);
            std::set<ESM::RefId> executableScripts{primaryRecord->mId};
            std::vector<ESM::RefId> discoveredGlobals;
            std::vector<ESM::RefId> discoveredJournals;
            std::vector<ESM::RefId> ownedJournals;
            std::vector<ESM::RefId> discoveredItems;
            std::vector<ESM::RefId> discoveredForeign;
            std::vector<ESM::RefId> discoveredAddedTopics;
            for (const auto& sc : bankRecords)
            {
                if (!executableScripts.contains(sc.mId)) continue;
                const auto analysis = analyzeScriptText(store, sc.mScriptText);
                for (const auto& s : analysis.startedCompanions) executableScripts.insert(s);
                for (const auto& g : analysis.globals) appendUnique(discoveredGlobals, g, MWScript::WorldScript::MaximumGlobals);
                for (const auto& j : analysis.journals) appendUnique(discoveredJournals, j, MWScript::DialogueState::MaximumRecords);
                for (const auto& j : analysis.writtenJournals) appendUnique(ownedJournals, j, MWScript::DialogueState::MaximumRecords);
                for (const auto& t : analysis.addedTopics) appendUnique(discoveredAddedTopics, t, MWScript::DialogueState::MaximumRecords);
                for (const auto& it : analysis.items) appendUnique(discoveredItems, it, 64);
                for (const auto& f : analysis.foreignRefs)
                    if (f != placed.base && isAdmittedForeign(f))
                        appendUnique(discoveredForeign, f, 62);
            }

            // First gather owner's own written journals from owner's topic INFOs.
            for (const auto& dial : store.get<ESM::Dialogue>())
            {
                if (dial.mType != ESM::Dialogue::Topic) continue;
                for (const auto& info : dial.mInfo)
                {
                    if (info.mActor != placed.base) continue;
                    const auto res = analyzeScriptText(store, info.mResultScript);
                    for (const auto& j : res.writtenJournals)
                        if (!claimedJournals.contains(j))
                            appendUnique(ownedJournals, j, MWScript::DialogueState::MaximumRecords);
                }
            }
            if (ownedJournals.empty())
                for (const auto& j : discoveredJournals)
                    if (!claimedJournals.contains(j))
                        appendUnique(ownedJournals, j, MWScript::DialogueState::MaximumRecords);

            const auto candidateTopics = collectCandidateTopics(placed.base, true, ownedJournals, claimedJournals,
                discoveredGlobals, discoveredJournals, discoveredItems, discoveredForeign, discoveredAddedTopics);

            std::shared_ptr<const SharedWorldScript> primaryProgram;
            std::vector<PersonalScripts::Definition::Member> members;
            try
            {
                const auto globals = resolveGlobals(discoveredGlobals);
                primaryProgram = std::make_shared<const SharedWorldScript>(
                    bankRecords.front(), globals, contentFingerprint, crypto, bankRecords, placed.base, true, discoveredForeign);
                for (size_t i = 1; i < bankRecords.size(); ++i)
                {
                    if (!executableScripts.contains(bankRecords[i].mId)) continue;
                    try
                    {
                        members.push_back({std::make_shared<const SharedWorldScript>(
                            bankRecords[i], globals, contentFingerprint, crypto, bankRecords, placed.base, true, discoveredForeign), false});
                    }
                    catch (const std::exception& memberError)
                    {
                        Log(Debug::Info) << "Content admission deferred companion script " << bankRecords[i].mId
                                         << " for " << placed.base << ": " << memberError.what();
                    }
                }
            }
            catch (const std::exception& error)
            {
                ++result.rejectedScripts;
                Log(Debug::Info) << "Content admission skipped NPC script " << primaryRecord->mId
                                 << " (" << placed.base << "): " << error.what();
                continue;
            }

            std::vector<ESM::RefId> initialTopics;
            auto admittedDialogues = compileAdmittedDialogues(*primaryProgram, placed.base, true,
                ownedJournals, discoveredJournals, discoveredAddedTopics, candidateTopics, initialTopics);
            if (admittedDialogues.empty())
            {
                ++result.rejectedScripts;
                continue;
            }

            const uint64_t storyId = allocateStoryId(placed.placement, primaryProgram->initial().runtime.script.mId);
            if (!openWorld)
                for (const auto& j : ownedJournals) claimedJournals.insert(j);
            recordAcquisitions(storyId, discoveredItems);
            result.stories.push_back(AdmittedStory{
                storyId, placed.placement, placed.base, placed.cell, false, false,
                std::move(primaryProgram), std::move(members), {},
                std::move(discoveredGlobals), std::move(admittedDialogues), std::move(initialTopics),
                std::move(discoveredForeign)});
        }

        // 3. Discover & capability-gate standalone scripted OnActivate containers and authored corpses.
        struct ActivationCandidate
        {
            uint64_t placement = 0;
            ESM::RefId base;
            ESM::RefId cell;
            ESM::RefId script;
        };
        std::vector<ActivationCandidate> activationCandidates;
        for (const auto& placed : sortedContainers)
        {
            if (mergedContainers.contains(placed.placement)) continue;
            if (openWorld && storeMergedContainerBases.contains(placed.base)) continue;
            const auto* cont = store.get<ESM::Container>().search(placed.base);
            if (!cont || cont->mScript.empty() || cont->mScript == sharedScript
                || !cont->mInventory.mList.empty() || placed.locked || placed.trapped || placed.keyed)
                continue;
            if (openWorld)
            {
                if (storeContainersByScript[cont->mScript] != 1
                    || cellContainersByScript[{placed.cell, cont->mScript}] != 1)
                    continue;
            }
            else
            {
                const auto groupIt = containersByScript.find(cont->mScript);
                if (groupIt == containersByScript.end() || groupIt->second.size() != 1)
                    continue;
            }
            activationCandidates.push_back({placed.placement, placed.base, placed.cell, cont->mScript});
        }
        for (const auto& placed : sortedNpcs)
        {
            const auto* npc = store.get<ESM::NPC>().search(placed.base);
            if (!npc || npc->mScript.empty() || npc->mScript == sharedScript) continue;
            const bool isCorpse = placed.initialCorpse
                || (npc->mNpdtType != ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS && npc->mNpdt.mHealth <= 0);
            if (!isCorpse) continue;
            if (openWorld)
            {
                if (storeCorpsesByScript[npc->mScript] != 1
                    || cellCorpsesByScript[{placed.cell, npc->mScript}] != 1)
                    continue;
            }
            else
            {
                const auto groupIt = corpsesByScript.find(npc->mScript);
                if (groupIt == corpsesByScript.end() || groupIt->second.size() != 1)
                    continue;
            }
            activationCandidates.push_back({placed.placement, placed.base, placed.cell, npc->mScript});
        }

        for (const auto& placed : activationCandidates)
        {
            if (result.stories.size() >= PersonalScripts::MaximumStories) break;
            const auto* scriptRecord = store.get<ESM::Script>().search(placed.script);
            if (!scriptRecord) continue;
            const auto analysis = analyzeScriptText(store, scriptRecord->mScriptText);
            if (!analysis.hasOnActivate || analysis.journals.empty()) continue;
            ++result.scannedScripts;

            std::vector<ESM::RefId> discoveredGlobals = analysis.globals;
            std::vector<ESM::RefId> discoveredJournals = analysis.journals;
            std::vector<ESM::RefId> ownedJournals = analysis.writtenJournals.empty() ? analysis.journals : analysis.writtenJournals;
            std::vector<ESM::RefId> discoveredItems = analysis.items;
            std::vector<ESM::RefId> discoveredForeign;
            std::vector<ESM::RefId> discoveredAddedTopics = analysis.addedTopics;
            for (const auto& f : analysis.foreignRefs)
                if (f != placed.base && isAdmittedForeign(f))
                    appendUnique(discoveredForeign, f, 62);

            const auto candidateTopics = collectCandidateTopics(placed.base, false, ownedJournals, claimedJournals,
                discoveredGlobals, discoveredJournals, discoveredItems, discoveredForeign, discoveredAddedTopics);

            std::shared_ptr<const SharedWorldScript> program;
            try
            {
                const auto globals = resolveGlobals(discoveredGlobals);
                program = std::make_shared<const SharedWorldScript>(
                    *scriptRecord, globals, contentFingerprint, crypto,
                    std::span<const ESM::Script>(scriptRecord, 1), placed.base, false, discoveredForeign);
            }
            catch (const std::exception& error)
            {
                ++result.rejectedScripts;
                Log(Debug::Info) << "Content admission skipped activation script " << scriptRecord->mId
                                 << " (" << placed.base << "): " << error.what();
                continue;
            }

            std::vector<ESM::RefId> initialTopics;
            auto admittedDialogues = compileAdmittedDialogues(*program, placed.base, false,
                ownedJournals, discoveredJournals, discoveredAddedTopics, candidateTopics, initialTopics);
            if (admittedDialogues.empty())
            {
                ++result.rejectedScripts;
                continue;
            }

            const uint64_t storyId = allocateStoryId(placed.placement, program->initial().runtime.script.mId);
            if (!openWorld)
                for (const auto& j : ownedJournals) claimedJournals.insert(j);
            recordAcquisitions(storyId, discoveredItems);
            result.scriptedContainerPlacements.push_back(placed.placement);
            result.stories.push_back(AdmittedStory{
                storyId, placed.placement, placed.base, placed.cell, true, false,
                std::move(program), {}, {},
                std::move(discoveredGlobals), std::move(admittedDialogues), std::move(initialTopics),
                std::move(discoveredForeign)});
        }

        return result;
    }
}
