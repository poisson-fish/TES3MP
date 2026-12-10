#ifndef TES3MP_NATIVE_CONTENT_ADMISSION_HPP
#define TES3MP_NATIVE_CONTENT_ADMISSION_HPP

#include "personal_script.hpp"
#include "world_script.hpp"
#include <apps/openmw/mwworld/esmstore.hpp>
#include <components/esm/refid.hpp>
#include <components/esm3/loaddial.hpp>
#include <components/esm3/loadscpt.hpp>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace TES3MP::Native
{
    struct ScriptTextAnalysis
    {
        std::vector<ESM::RefId> globals;
        std::vector<ESM::RefId> companions;
        std::vector<ESM::RefId> startedCompanions;
        std::vector<ESM::RefId> journals;
        std::vector<ESM::RefId> writtenJournals;
        std::vector<ESM::RefId> addedTopics;
        std::vector<ESM::RefId> items;
        std::vector<ESM::RefId> foreignRefs;
        bool hasOnActivate = false;
    };

    // Bounded lexical scan of MWScript source/result text against loaded ESM records.
    // Never executes scripts; only extracts candidate globals, companion scripts,
    // journal IDs, referenced item records, and explicit foreign reference targets.
    ScriptTextAnalysis analyzeScriptText(const MWWorld::ESMStore& store, std::string_view text);

    // Transitive companion bank discovery (StartScript/StopScript/ScriptRunning/script.local)
    // bounded by maxScripts.
    std::vector<ESM::Script> discoverCompanionScripts(const MWWorld::ESMStore& store,
        const ESM::Script& primary, size_t maxScripts = PersonalScripts::MaximumScriptsPerBank);

    struct BoundNpcPlacement
    {
        uint64_t placement = 0;
        ESM::RefId base;
        ESM::RefId cell;
        bool initialCorpse = false;
    };

    struct BoundActivatorPlacement
    {
        uint64_t placement = 0;
        ESM::RefId base;
        ESM::RefId cell;
    };

    struct BoundContainerPlacement
    {
        uint64_t placement = 0;
        ESM::RefId base;
        ESM::RefId cell;
        bool locked = false;
        bool trapped = false;
        bool keyed = false;
        bool leveled = false;
    };

    struct AdmittedAcquisition
    {
        uint64_t story = 0;
        uint64_t container = 0;
        ESM::RefId item;
        int count = 0;
    };

    struct AdmittedStory
    {
        uint64_t story = 0;
        uint64_t placement = 0;
        ESM::RefId sourceBase;
        ESM::RefId sourceCell;
        bool containerActivation = false;
        bool activatorSource = false;
        std::shared_ptr<const SharedWorldScript> primary;
        std::vector<PersonalScripts::Definition::Member> members;
        std::vector<PersonalScripts::Definition::ScriptedActivation> activations;
        std::vector<ESM::RefId> globals;
        std::vector<ESM::Dialogue> dialogues;
        std::vector<ESM::RefId> initialTopics;
        std::vector<ESM::RefId> foreignTargets;
    };

    struct AdmittedContentStories
    {
        static constexpr uint64_t AutoStoryIdBase = 10000;
        std::vector<AdmittedStory> stories;
        std::vector<AdmittedAcquisition> acquisitions;
        std::vector<uint64_t> scriptedContainerPlacements;
        size_t scannedScripts = 0;
        size_t rejectedScripts = 0;
    };

    // Content-driven discovery & capability-gated admission of personal stories,
    // scripted container activations, and quest-item acquisition routes from bound
    // cell placements. Every candidate is compiled and verified against OpenMW's
    // proven server opcode/capability policy; unsupported scripts fail closed and
    // are skipped rather than admitted or hardcoded by quest name.
    AdmittedContentStories discoverAdmittedStories(
        const MWWorld::ESMStore& store,
        std::string_view contentFingerprint,
        std::span<const BoundNpcPlacement> npcs,
        std::span<const BoundContainerPlacement> containers,
        const ESM::RefId& sharedScript,
        CredentialCrypto& crypto,
        const std::function<bool(ESM::RefId, uint64_t)>& validateDisableEncounter,
        uint64_t storyIdBase = AdmittedContentStories::AutoStoryIdBase,
        std::span<const uint64_t> reservedStoryIds = {},
        std::span<const BoundActivatorPlacement> activators = {},
        bool openWorld = false);
}

#endif
