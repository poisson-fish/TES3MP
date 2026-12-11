#include "worldscript.hpp"
#include "aiextensions.hpp"
#include "cellextensions.hpp"
#include "containerextensions.hpp"
#include "controlextensions.hpp"
#include "transformationextensions.hpp"

#include "interpretercontext.hpp"
#include "locals.hpp"
#include "miscextensions.hpp"
#include "scriptstate.hpp"
#include "dialogueextensions.hpp"
#include "statsextensions.hpp"

#include <components/compiler/context.hpp>
#include <components/compiler/errorhandler.hpp>
#include <components/compiler/fileparser.hpp>
#include <components/compiler/extensions.hpp>
#include <components/compiler/extensions0.hpp>
#include <components/compiler/generator.hpp>
#include <components/compiler/opcodes.hpp>
#include <components/compiler/quickfileparser.hpp>
#include <components/compiler/exception.hpp>
#include <components/compiler/scanner.hpp>
#include <components/compiler/tokenloc.hpp>
#include <components/esm3/loadscpt.hpp>
#include <components/interpreter/installopcodes.hpp>
#include <components/interpreter/interpreter.hpp>
#include <components/misc/strings/algorithm.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace MWScript
{
    namespace
    {
        void require(bool value, const char* message)
        {
            if (!value) throw std::invalid_argument(message);
        }
        void name(std::string_view value)
        {
            require(!value.empty() && value.size() <= WorldScript::MaximumNameBytes
                && value.find('\0') == std::string_view::npos, "Invalid world script name");
        }
        char type(const ESM::Variant& value)
        {
            switch (value.getType())
            {
                case ESM::VT_Short: return 's';
                case ESM::VT_Long: return 'l';
                case ESM::VT_Float: return 'f';
                default: throw std::invalid_argument("Invalid world global type");
            }
        }
        const ESM::Global* find(std::span<const ESM::Global> globals, std::string_view id)
        {
            const auto found = std::ranges::find_if(globals,
                [&](const auto& global) { return ::Misc::StringUtils::ciEqual(global.mId.getRefIdString(), id); });
            return found == globals.end() ? nullptr : &*found;
        }
        char calendarGlobalType(std::string_view id)
        {
            if (::Misc::StringUtils::ciEqual(id, "gamehour") || ::Misc::StringUtils::ciEqual(id, "timescale"))
                return 'f';
            if (::Misc::StringUtils::ciEqual(id, "day") || ::Misc::StringUtils::ciEqual(id, "month")
                || ::Misc::StringUtils::ciEqual(id, "year") || ::Misc::StringUtils::ciEqual(id, "dayspassed"))
                return 's';
            return ' ';
        }
        char crimeGlobalType(std::string_view id)
        {
            if (::Misc::StringUtils::ciEqual(id, "crimegolddiscount")
                || ::Misc::StringUtils::ciEqual(id, "crimegoldturnin"))
                return 'l';
            if (::Misc::StringUtils::ciEqual(id, "pchascrimegold")
                || ::Misc::StringUtils::ciEqual(id, "pchasgolddiscount")
                || ::Misc::StringUtils::ciEqual(id, "pchasturnin"))
                return 's';
            return ' ';
        }
        class Context final : public InterpreterContext
        {
            std::vector<ESM::Global>& mGlobals;
            std::span<const ESM::Global> mReadOnlyGlobals;
            std::vector<std::string>& mPresentation;
            bool mSourceClock = false;
            ESM::Variant& global(std::string_view id) const
            {
                const auto* found = find(mGlobals, id);
                require(found != nullptr, "World global lacks explicit ownership");
                return mGlobals[found - mGlobals.data()].mValue;
            }
            const ESM::Variant& readGlobal(std::string_view id) const
            {
                if (const auto* found = find(mGlobals, id)) return found->mValue;
                if (const auto* borrowed = find(mReadOnlyGlobals, id)) return borrowed->mValue;
                throw std::invalid_argument("World global lacks explicit ownership");
            }
            void present(std::string_view message)
            {
                require(message.size() <= WorldScript::MaximumMessageBytes
                    && mPresentation.size() < WorldScript::MaximumMessages, "World script presentation budget exceeded");
                mPresentation.emplace_back(message);
            }
            [[noreturn]] static void unavailable()
            {
                throw std::invalid_argument("World script requires unavailable player/reference context");
            }
        public:
            Context(Locals& locals, std::vector<ESM::Global>& globals, std::vector<std::string>& presentation)
                : InterpreterContext(&locals, {}), mGlobals(globals), mPresentation(presentation) {}
            Context(Locals& locals, std::vector<ESM::Global>& globals, std::vector<std::string>& presentation,
                const ExecutionContext& execution, const MWWorld::ESMStore& content, const ReferenceResolver& resolver,
                ScriptState* bank, DialogueState* dialogue, MWMechanics::NpcStats* sourceNpcStats, ReferenceState* referenceState,
                bool sourceClock, std::span<const ESM::Global> readOnlyGlobals = {})
                : InterpreterContext(&locals, execution, content, resolver, nullptr, bank, dialogue, sourceNpcStats, referenceState)
                , mGlobals(globals), mReadOnlyGlobals(readOnlyGlobals), mPresentation(presentation), mSourceClock(sourceClock) {}

            float getSecondsPassed() const override
            { require(mSourceClock, "Story clock not admitted"); return 1.f / 30; }

            int getGlobalShort(std::string_view id) const override { return readGlobal(id).getInteger(); }
            int getGlobalLong(std::string_view id) const override { return readGlobal(id).getInteger(); }
            float getGlobalFloat(std::string_view id) const override { return readGlobal(id).getFloat(); }
            void setGlobalShort(std::string_view id, int value) override { global(id).setInteger(value); }
            void setGlobalLong(std::string_view id, int value) override { global(id).setInteger(value); }
            void setGlobalFloat(std::string_view id, float value) override { global(id).setFloat(value); }
            char getGlobalType(std::string_view id) const override
            {
                if (const auto* found = find(mGlobals, id)) return type(found->mValue);
                if (const auto* borrowed = find(mReadOnlyGlobals, id)) return type(borrowed->mValue);
                return ' ';
            }
            std::vector<std::string> getGlobals() const override
            {
                std::vector<std::string> result;
                for (const auto& global : mGlobals) result.emplace_back(global.mId.getRefIdString());
                for (const auto& global : mReadOnlyGlobals)
                    if (!find(mGlobals, global.mId.getRefIdString()))
                        result.emplace_back(global.mId.getRefIdString());
                return result;
            }
            void messageBox(std::string_view message, const std::vector<std::string>& buttons) override
            { require(buttons.empty(), "Interactive world script presentation unavailable"); present(message); }
            void report(const std::string& message) override { present(message); }

            std::string getActionBinding(std::string_view) const override { unavailable(); }
            std::string_view getActorName() const override { unavailable(); }
            std::string_view getNPCRace() const override { unavailable(); }
            std::string_view getNPCClass() const override { unavailable(); }
            std::string_view getNPCFaction() const override { unavailable(); }
            std::string_view getNPCRank() const override { unavailable(); }
            std::string_view getPCName() const override { unavailable(); }
            std::string_view getPCRace() const override { unavailable(); }
            std::string_view getPCClass() const override { unavailable(); }
            std::string_view getPCRank() const override { unavailable(); }
            std::string_view getPCNextRank() const override { unavailable(); }
            int getPCBounty() const override
            {
                if (getExecutionContext())
                    return getPcCrimeLevel();
                unavailable();
            }
            std::string_view getCurrentCellName() const override { unavailable(); }
        };
        class CompilerContext final : public Compiler::Context
        {
            const std::vector<ESM::Global>& mGlobals;
            const std::vector<std::pair<ESM::RefId, Compiler::Locals>>& mMembers;
            ESM::RefId mReference;
            bool mAllowPlayer = false;
            bool mAllowExplicitNpc = false;
        public:
            CompilerContext(const std::vector<ESM::Global>& globals,
                const std::vector<std::pair<ESM::RefId, Compiler::Locals>>& members, const ESM::RefId& reference = {},
                bool allowPlayer = false, bool allowExplicitNpc = false)
                : mGlobals(globals), mMembers(members), mReference(reference), mAllowPlayer(allowPlayer)
                , mAllowExplicitNpc(allowExplicitNpc) {}
            bool canDeclareLocals() const override { return true; }
            char getGlobalType(const std::string& id) const override
            {
                if (const auto* found = find(mGlobals, id)) return type(found->mValue);
                if (!mReference.empty())
                {
                    if (const char cal = calendarGlobalType(id); cal != ' ') return cal;
                }
                if (mAllowPlayer)
                {
                    if (const char crime = crimeGlobalType(id); crime != ' ') return crime;
                }
                return ' ';
            }
            std::pair<char, bool> getMemberType(const std::string& name, const ESM::RefId& id) const override
            {
                for (const auto& [script, locals] : mMembers)
                    if (script == id) return {locals.getType(name), false};
                return {' ', false};
            }
            bool isId(const ESM::RefId& id) const override
            {
                if (mAllowExplicitNpc && id.is<ESM::StringRefId>() && !id.empty() && id != "player"
                    && id.getRefIdString().size() <= WorldScript::MaximumNameBytes
                    && id.getRefIdString().find('\0') == std::string_view::npos)
                    return true;
                return (mAllowPlayer && id == "player")
                    || (!mReference.empty() && id == mReference)
                    || std::ranges::any_of(mMembers, [&](const auto& entry) { return entry.first == id; });
            }
        };
        class Errors final : public Compiler::ErrorHandler
        {
            // Never log source text or let unsupported content expand diagnostics.
            void report(const std::string& message, const Compiler::TokenLoc& loc, Type type) override
            {
                // Stock Morrowind scripts occasionally write single `=` in `if` comparisons
                // (e.g. `if ( GetJournalIndex "MS_Lookout" = 20 )`), which OpenMW's scanner
                // lexes directly as S_cmpEQ. Every other warning remains a hard failure.
                if (type == WarningMessage && message == "invalid operator =, treating it as ==")
                    return;
                if (type == WarningMessage) ++disallowedWarnings;
                if (first.empty())
                    first = "line " + std::to_string(loc.mLine + 1) + ": " + message.substr(0, 64);
            }
            void report(const std::string& message, Type type) override
            {
                if (type == WarningMessage) ++disallowedWarnings;
                if (first.empty()) first = message.substr(0, 64);
            }
        public:
            std::string first;
            int disallowedWarnings = 0;
        };
        void numeric(const ESM::Variant& value)
        {
            const auto kind = type(value);
            const float number = value.getFloat();
            require(std::isfinite(number), "Nonfinite world global");
            if (kind != 'f')
            {
                require(double(number) >= std::numeric_limits<int32_t>::min()
                    && double(number) <= std::numeric_limits<int32_t>::max(), "World global integer exceeds range");
                // Stock GLOB stores integers as FLTV. Do not acknowledge a value
                // whose stock serialization would truncate or round on recovery.
                require(static_cast<int32_t>(number) == value.getInteger()
                    && (kind != 's' || (value.getInteger() >= std::numeric_limits<int16_t>::min()
                        && value.getInteger() <= std::numeric_limits<int16_t>::max())),
                    "World global cannot round-trip through stock serialization");
            }
        }
    }

    WorldScript::WorldScript(const ESM::Script& script, std::vector<ESM::Global> ownedGlobals,
        std::span<const ESM::Script> bank, const ESM::RefId& sourceRecord, bool lifeEvents,
        std::span<const ESM::RefId> foreignTargets)
        : mId(script.mId), mGlobals(std::move(ownedGlobals)), mBank(!bank.empty()), mSource(sourceRecord), mLifeEvents(lifeEvents)
    {
        require(mId.is<ESM::StringRefId>(), "World script ID must be a content string");
        name(mId.getRefIdString());
        require(!script.mScriptText.empty() && script.mScriptText.size() <= MaximumSourceBytes
            && script.mScriptText.find('\0') == std::string::npos, "World script source exceeds bounds");
        require(mGlobals.size() <= MaximumGlobals, "World global budget exceeded");
        for (std::size_t i = 0; i < mGlobals.size(); ++i)
        {
            const auto& global = mGlobals[i];
            require(global.mId.is<ESM::StringRefId>() && global.mRecordFlags == 0, "Invalid owned world global");
            name(global.mId.getRefIdString());
            numeric(global.mValue);
            for (std::size_t j = 0; j < i; ++j)
                require(global.mId != mGlobals[j].mId, "Duplicate world global ownership");
        }
        require(bank.size() <= 8, "Script bank exceeds bounds");
        require(foreignTargets.size() <= MaximumForeignTargets, "Foreign target budget exceeded");
        for (std::size_t i = 0; i < foreignTargets.size(); ++i)
        {
            require(foreignTargets[i].is<ESM::StringRefId>() && !foreignTargets[i].empty()
                && foreignTargets[i] != "player" && foreignTargets[i] != mSource,
                "Invalid foreign script target identity");
            name(foreignTargets[i].getRefIdString());
            for (std::size_t j = 0; j < i; ++j)
                require(foreignTargets[i] != foreignTargets[j], "Duplicate foreign script target");
        }
        mForeignTargets.assign(foreignTargets.begin(), foreignTargets.end());
        std::vector<std::pair<ESM::RefId, Compiler::Locals>> members;
        require(mSource.empty() || (mBank && mSource.is<ESM::StringRefId>()), "Source query requires a script bank");
        if (!mSource.empty()) name(mSource.getRefIdString());
        CompilerContext context(mGlobals, members, mSource, !mSource.empty(), !mSource.empty());
        for (const auto& member : bank)
        {
            require(member.mId.is<ESM::StringRefId>(), "Invalid bank script identity");
            name(member.mId.getRefIdString());
            require(!member.mScriptText.empty() && member.mScriptText.size() <= MaximumSourceBytes
                && member.mScriptText.find('\0') == std::string::npos, "Bank script source exceeds bounds");
            require(std::ranges::none_of(members, [&](const auto& entry) { return entry.first == member.mId; }),
                "Repeated bank script");
            Compiler::Locals locals;
            Errors declarations;
            Compiler::QuickFileParser parser(declarations, context, locals);
            std::istringstream source(member.mScriptText);
            Compiler::Scanner scanner(declarations, source, nullptr);
            scanner.scan(parser);
            require(declarations.isGood(), "Invalid bank declarations");
            size_t count = 0;
            for (const char kind : {'s', 'l', 'f'})
                for (const auto& local : std::as_const(locals).get(kind)) { name(local); ++count; }
            require(count <= MaximumLocals, "Bank locals exceed bounds");
            members.emplace_back(member.mId, std::move(locals));
        }
        require(!mBank || std::ranges::any_of(members, [&](const auto& entry) { return entry.first == mId; }),
            "Caller lacks bank ownership");
        mMembers = members;
        require(!mLifeEvents || (mBank && !mSource.empty()), "Life events require a source bank");
        Compiler::Extensions extensions;
        if (mBank)
        {
            Misc::registerScriptOpcodes(extensions);
            Dialogue::registerJournalQueryOpcode(extensions);
            if (!mSource.empty())
            {
                Dialogue::registerSourceJournalOpcodes(extensions);
                Misc::registerSourceWaitOpcodes(extensions);
                Misc::registerCrimeOpcodes(extensions);
                if (!mForeignTargets.empty()) Misc::registerEnableOpcodes(extensions);
                Cell::registerStateOpcodes(extensions);
                Stats::registerHealthOpcodes(extensions);
                Stats::registerSpellOpcodes(extensions);
                Stats::registerCrimeLevelOpcodes(extensions);
                Ai::registerCombatOpcodes(extensions);
                Ai::registerActivityOpcodes(extensions);
                Control::registerSneakOpcodes(extensions);
                Transformation::registerPositionOpcodes(extensions, false);
                Container::registerItemOpcodes(extensions);
            }
            if (mLifeEvents) Stats::registerDeathOpcodes(extensions);
            context.setExtensions(&extensions);
        }
        Errors errors;
        // Stock compilation can warn and skip unknown instructions. Admission
        // must not turn an unsupported script into a successful no-op.
        errors.setWarningsMode(1);
        Compiler::FileParser parser(errors, context);
        std::istringstream source(script.mScriptText);
        Compiler::Scanner scanner(errors, source, context.getExtensions());
        bool compiled = true;
        try { scanner.scan(parser); }
        catch (const Compiler::SourceException&) { compiled = false; }
        if (!compiled || !errors.isGood() || errors.disallowedWarnings != 0)
            throw std::invalid_argument("World script " + std::string(mId.getRefIdString()) + ": " + errors.first);
        mDeclarations = parser.getLocals();
        mProgram = parser.getProgram();
        require(mProgram.mInstructions.size() <= MaximumInstructions,
            "World script program exceeds bounds");
        if (!mSource.empty())
        {
            for (std::size_t i = 0; i < mProgram.mInstructions.size(); ++i)
            {
                const auto instruction = mProgram.mInstructions[i];
                for (const int op : {Compiler::Misc::opcodeGetDisabledExplicit, Compiler::Misc::opcodeDisableExplicit,
                         Compiler::Misc::opcodeEnableExplicit,
                         Compiler::Misc::opcodeOnActivateExplicit, Compiler::Misc::opcodeActivateExplicit,
                         Compiler::Stats::opcodeGetDynamicExplicit, Compiler::Stats::opcodeGetDynamicGetRatioExplicit,
                         Compiler::Stats::opcodeOnDeathExplicit, Compiler::Transformation::opcodeGetPosExplicit,
                         Compiler::Transformation::opcodeGetAngleExplicit, Compiler::Ai::opcodeGetAiPackageDoneExplicit,
                         Compiler::Ai::opcodeGetCurrentAiPackageExplicit, Compiler::Dialogue::opcodeForceGreetingExplicit,
                         Compiler::Control::opcodeForceSneakExplicit, Compiler::Control::opcodeClearForceSneakExplicit,
                         Compiler::Control::opcodeGetForceSneakExplicit})
                    if (instruction == Compiler::Generator::segment5(op))
                    {
                        require(i >= 2 && (mProgram.mInstructions[i - 2] >> 24) == 0
                                && mProgram.mInstructions[i - 1] == Compiler::Generator::segment5(4),
                            "Invalid explicit source opcode sequence");
                        const auto intIdx = std::size_t(mProgram.mInstructions[i - 2] & 0xffffffu);
                        require(intIdx < mProgram.mIntegers.size(), "Explicit source integer literal out of range");
                        const auto strIdx = std::size_t(mProgram.mIntegers[intIdx]);
                        require(strIdx < mProgram.mStrings.size(), "Explicit source string literal out of range");
                        const auto targetId = ESM::RefId::stringRefId(mProgram.mStrings[strIdx]);
                        require(targetId == mSource
                                || std::ranges::find(mForeignTargets, targetId) != mForeignTargets.end(),
                            "Scheduled source bank explicit opcode targets foreign reference");
                    }
            }
        }
        std::size_t count = 0;
        for (const char kind : {'s', 'l', 'f'})
            for (const auto& local : std::as_const(mDeclarations).get(kind)) { name(local); ++count; }
        require(count <= MaximumLocals, "World script locals exceed bounds");
        for (const auto& literal : mProgram.mStrings)
            require(literal.size() <= MaximumMessageBytes && literal.find_first_of("%^") == std::string::npos,
                "World script supports bounded literal presentation only");
    }

    WorldScript::State WorldScript::initial() const
    {
        State state{{}, mGlobals};
        state.script.mId = mId;
        state.script.mRunning = true;
        for (const char kind : {'s', 'l', 'f'})
            for (const auto& local : mDeclarations.get(kind))
            {
                ESM::Variant zero;
                zero.setType(kind == 'f' ? ESM::VT_Float : ESM::VT_Int);
                state.script.mLocals.mVariables.emplace_back(local, zero);
            }
        validate(state);
        return state;
    }

    void WorldScript::validate(const State& state) const
    {
        require(state.script.mId == mId && (mBank || state.script.mRunning) && state.script.mTargetId.empty()
            && !state.script.mTargetRef.isSet(), "World script state/context mismatch");
        require(state.script.mLocals.mVariables.size() <= MaximumLocals, "World script locals exceed bounds");
        Locals::validateRestore(state.script.mLocals, mDeclarations);
        require(state.globals.size() == mGlobals.size(), "World global ownership mismatch");
        for (std::size_t i = 0; i < mGlobals.size(); ++i)
        {
            require(state.globals[i].mId == mGlobals[i].mId && state.globals[i].mRecordFlags == 0
                && state.globals[i].mValue.getType() == mGlobals[i].mValue.getType(), "World global binding mismatch");
            numeric(state.globals[i].mValue);
        }
    }

    WorldScript::Invocation WorldScript::execute(const State& before, Interpreter::ExecutionTrace* trace) const
    { return executeImpl(before, trace, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr); }

    WorldScript::Invocation WorldScript::execute(const State& before, const ExecutionContext& execution,
        const MWWorld::ESMStore& content, const ReferenceResolver& resolver, Interpreter::ExecutionTrace* trace,
        ScriptState* bank, GlobalScriptDesc* caller, DialogueState* dialogue, const Interpreter::Program* result,
        MWMechanics::NpcStats* sourceNpcStats, ReferenceState* referenceState,
        std::span<const ESM::Global> readOnlyGlobals) const
    { return executeImpl(before, trace, &execution, &content, &resolver, bank, caller, dialogue, result, sourceNpcStats, referenceState, readOnlyGlobals); }

    WorldScript::Invocation WorldScript::executeImpl(const State& before, Interpreter::ExecutionTrace* trace,
        const ExecutionContext* execution, const MWWorld::ESMStore* content, const ReferenceResolver* resolver,
        ScriptState* bank, GlobalScriptDesc* caller, DialogueState* dialogue, const Interpreter::Program* program,
        MWMechanics::NpcStats* sourceNpcStats, ReferenceState* referenceState,
        std::span<const ESM::Global> readOnlyGlobals) const
    {
        validate(before);
        Invocation result{before, {}};
        require(mBank ? (execution && bank && caller) : (!bank && !caller), "Bank execution lacks staged ownership");
        if (mBank)
        {
            const auto binding = bank->resolve(*execution, mId);
            const auto* target = std::get_if<MWWorld::Ptr>(&caller->mTarget);
            require(&binding.instance == caller && &binding.declarations == &mDeclarations
                && caller->mLocals.getScriptId() == mId && (program || (caller->mRunning && before.script.mRunning))
                && target && target->isEmpty(), "Bank caller/target mismatch");
        }
        auto restored = Locals::restore(before.script.mLocals, mId, mDeclarations);
        auto& locals = caller ? caller->mLocals : restored;
        auto context = execution
            ? std::make_unique<Context>(locals, result.state.globals, result.presentation, *execution, *content, *resolver, bank, dialogue, sourceNpcStats, referenceState, !mSource.empty(), readOnlyGlobals)
            : std::make_unique<Context>(locals, result.state.globals, result.presentation);
        Interpreter::Interpreter interpreter;
        Interpreter::installOpcodes(interpreter);
        if (mBank) Misc::installScriptOpcodes(interpreter);
        if (!mSource.empty())
        {
            Misc::installSourceWaitOpcodes(interpreter, !referenceState);
            Cell::installStateOpcodes(interpreter);
        }
        if (mLifeEvents) Stats::installDeathOpcodes(interpreter);
        if (!mSource.empty()) Stats::installHealthOpcodes(interpreter);
        if (dialogue && program) Dialogue::installJournalOpcodes(interpreter);
        else if (dialogue && !mSource.empty()) Dialogue::installSourceJournalOpcodes(interpreter);
        else if (mBank) Dialogue::installJournalQueryOpcode(interpreter);
        if (sourceNpcStats) Stats::installDispositionResultOpcode(interpreter);
        if (referenceState)
        {
            Misc::installDisableOpcodes(interpreter);
            Misc::installEnableOpcodes(interpreter);
            Misc::installCrimeOpcodes(interpreter);
            Stats::installCrimeLevelOpcodes(interpreter);
            Control::installSneakOpcodes(interpreter);
        }
        if (referenceState || !mSource.empty()) Transformation::installPositionOpcodes(interpreter);
        if (referenceState) Ai::installActivityOpcodes(interpreter);
        if (referenceState || !mSource.empty()) Ai::installCombatOpcodes(interpreter);
        if (referenceState || !mSource.empty()) Container::installItemOpcodes(interpreter);
        if (referenceState || !mSource.empty()) Stats::installSpellOpcodes(interpreter);
        // Every admitted opcode is stock core bytecode. At most one stack value
        // is allocated per executed instruction; loops and presentation are bounded.
        interpreter.run(program ? *program : mProgram, *context, MaximumExecutedInstructions, trace);
        result.state.script.mLocals.mVariables.clear();
        require(locals.write(result.state.script.mLocals, mDeclarations), "World script locals unavailable");
        if (caller) result.state.script.mRunning = caller->mRunning;
        validate(result.state);
        return result;
    }

    Interpreter::Program WorldScript::compileResult(std::string_view text, bool physical, const ESM::RefId& reference,
        bool restoration, bool relocation, bool activity, bool crime) const
    {
        require(mBank && text.size() <= MaximumSourceBytes && text.find('\0') == std::string_view::npos,
            "Dialogue result source exceeds bounds or lacks bank");
        const bool allowPlayerRef = physical || crime;
        CompilerContext context(mGlobals, mMembers, allowPlayerRef ? reference : ESM::RefId{}, allowPlayerRef, !restoration);
        Compiler::Extensions extensions;
        Misc::registerScriptOpcodes(extensions);
        Compiler::Dialogue::registerExtensions(extensions);
        Stats::registerDispositionResultOpcode(extensions);
        if (physical)
        {
            Misc::registerDisableOpcodes(extensions);
            Misc::registerCrimeOpcodes(extensions);
            Container::registerItemOpcodes(extensions);
            Stats::registerSpellOpcodes(extensions);
            Stats::registerCrimeLevelOpcodes(extensions);
            Ai::registerCombatOpcodes(extensions);
            Control::registerSneakOpcodes(extensions);
        }
        else if (crime)
        {
            Misc::registerCrimeOpcodes(extensions);
            Container::registerItemOpcodes(extensions);
            Stats::registerCrimeLevelOpcodes(extensions);
            Ai::registerCombatOpcodes(extensions);
        }
        require(!restoration || (physical && !reference.empty()), "Restoration lacks bounded source");
        if (restoration || (physical && !mForeignTargets.empty())) Misc::registerEnableOpcodes(extensions);
        require(!relocation || (physical && !reference.empty()), "Relocation lacks bounded source");
        if (relocation) Transformation::registerPositionOpcodes(extensions);
        require(!activity || (physical && !reference.empty()), "Activity lacks bounded source");
        if (activity) Ai::registerActivityOpcodes(extensions);
        context.setExtensions(&extensions);
        std::string source = "begin " + std::string(mId.getRefIdString()) + "\n";
        for (const auto kind : {'s', 'l', 'f'})
            for (const auto& local : mDeclarations.get(kind))
                source += std::string(kind == 's' ? "short " : kind == 'l' ? "long " : "float ") + local + "\n";
        source.append(text); source += "\nend\n";
        Errors errors; errors.setWarningsMode(1);
        Compiler::FileParser parser(errors, context);
        std::istringstream stream(source);
        Compiler::Scanner scanner(errors, stream, &extensions);
        try { scanner.scan(parser); }
        catch (const Compiler::SourceException&) { throw std::invalid_argument("Invalid dialogue result: " + errors.first); }
        if (!errors.isGood() || errors.disallowedWarnings != 0)
            throw std::invalid_argument("Invalid dialogue result: " + errors.first);
        // Result blocks cannot introduce or alter the actor's declarations.
        for (const char kind : {'s', 'l', 'f'})
            require(parser.getLocals().get(kind) == mDeclarations.get(kind), "Dialogue result changed declarations");
        auto program = parser.getProgram();
        require(program.mInstructions.size() <= MaximumInstructions, "Dialogue result program exceeds bounds");
        for (const auto& literal : program.mStrings)
            require(literal.size() <= MaximumMessageBytes && literal.find_first_of("%^") == std::string::npos,
                "Dialogue result literal exceeds bounds");
        return program;
    }
}
