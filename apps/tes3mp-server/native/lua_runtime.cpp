#include "lua_runtime.hpp"

#include <apps/openmw/mwclass/classes.hpp>
#include <apps/openmw/mwlua/context.hpp>
#include <apps/openmw/mwlua/globalscripts.hpp>
#include <apps/openmw/mwlua/localscripts.hpp>
#include <apps/openmw/mwlua/luaevents.hpp>
#include <apps/openmw/mwlua/mwscriptbindings.hpp>
#include <apps/openmw/mwlua/objectbindings.hpp>
#include <apps/openmw/mwlua/userdataserializer.hpp>
#include <apps/openmw/mwscript/executioncontext.hpp>
#include <apps/openmw/mwscript/interpretercontext.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <components/debug/debuglog.hpp>
#include <components/esm/luascripts.hpp>
#include <components/esm3/esmreader.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/loadcont.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/files/hash.hpp>
#include <components/lua/asyncpackage.hpp>
#include <components/lua/configuration.hpp>
#include <components/lua/luastate.hpp>
#include <components/lua/serialization.hpp>
#include <components/lua/storage.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/registerarchives.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <sstream>
#include <stdexcept>

namespace TES3MP::Native
{
    namespace
    {
        void require(bool condition, const char* message)
        {
            if (!condition) throw std::invalid_argument(message);
        }

        void putWord(std::vector<char>& out, uint64_t value)
        {
            for (int i = 0; i < 8; ++i)
                out.push_back(static_cast<char>((value >> (8 * i)) & 0xffu));
        }

        uint64_t getWord(std::span<const char> bytes, size_t& offset)
        {
            require(bytes.size() - offset >= 8, "Truncated Lua runtime image");
            uint64_t value = 0;
            for (int i = 0; i < 8; ++i)
                value |= uint64_t(static_cast<unsigned char>(bytes[offset++])) << (8 * i);
            return value;
        }

        std::span<const char> getSpan(std::span<const char> bytes, size_t& offset, size_t length)
        {
            require(length <= bytes.size() - offset, "Truncated Lua runtime payload");
            auto result = bytes.subspan(offset, length);
            offset += length;
            return result;
        }

        std::string encodeLuaScripts(const ESM::LuaScripts& data)
        {
            std::ostringstream stream(std::ios::binary);
            ESM::ESMWriter writer;
            writer.setVersion(ESM::VER_130);
            writer.setType(0);
            writer.setFormatVersion(ESM::CurrentSaveGameFormatVersion);
            writer.setRecordCount(1);
            writer.save(stream);
            writer.startRecord("LUAM");
            data.save(writer);
            writer.endRecord("LUAM");
            writer.close();
            return stream.str();
        }

        ESM::LuaScripts decodeLuaScripts(std::span<const char> bytes)
        {
            auto stream = std::make_unique<std::istringstream>(std::string(bytes.data(), bytes.size()), std::ios::binary);
            ESM::ESMReader reader;
            reader.open(std::move(stream), {});
            require(reader.hasMoreRecs() && reader.getRecName() == ESM::fourCC("LUAM"), "Invalid Lua scripts record");
            reader.getRecHeader();
            ESM::LuaScripts data;
            data.load(reader);
            require(!reader.hasMoreRecs(), "Trailing Lua scripts record");
            return data;
        }

        std::string encodeLuaEvents(const MWLua::LuaEvents& events)
        {
            std::ostringstream stream(std::ios::binary);
            ESM::ESMWriter writer;
            writer.setVersion(ESM::VER_130);
            writer.setType(0);
            writer.setFormatVersion(ESM::CurrentSaveGameFormatVersion);
            writer.setRecordCount(1);
            writer.save(stream);
            writer.startRecord("LUAW");
            events.save(writer);
            writer.endRecord("LUAW");
            writer.close();
            return stream.str();
        }

        void decodeLuaEvents(MWLua::LuaEvents& events, lua_State* lua, std::span<const char> bytes,
            const LuaUtil::UserdataSerializer* serializer)
        {
            auto stream = std::make_unique<std::istringstream>(std::string(bytes.data(), bytes.size()), std::ios::binary);
            ESM::ESMReader reader;
            reader.open(std::move(stream), {});
            require(reader.hasMoreRecs() && reader.getRecName() == ESM::fourCC("LUAW"), "Invalid Lua events record");
            reader.getRecHeader();
            const std::map<int, int> identityMap;
            events.load(lua, reader, identityMap, serializer);
            require(!reader.hasMoreRecs(), "Trailing Lua events record");
        }

        struct ScopedLuaResolver final : MWScript::ReferenceResolver
        {
            MWWorld::Ptr resolve(const MWScript::ExecutionContext&, const ESM::RefId&, bool) const override
            {
                throw std::invalid_argument("Unbound reference in server Lua runtime");
            }
        };
    }

    struct NativeLuaRuntime::SnapshotData
    {
        uint64_t tick = 0;
        double simTime = 0.0;
        double gameTime = 0.0;
        ESM::LuaScripts globalScripts;
        std::vector<std::pair<uint64_t, ESM::LuaScripts>> localScripts;
        LuaUtil::LuaStorage::Snapshot globalStorage;
        MWLua::LuaEvents::Snapshot events;
    };

    struct NativeLuaRuntime::Impl
    {
        struct LocalEntry
        {
            LuaBoundObject binding;
            std::unique_ptr<MWWorld::ManualRef> ref;
            std::unique_ptr<MWLua::LocalScripts> scripts;
        };

        uint64_t campaignId = 0;
        size_t admittedScripts = 0;
        CredentialDigest identity{};
        VFS::Manager vfs;
        LuaUtil::ScriptsConfiguration cfg;
        std::unique_ptr<LuaUtil::LuaState> lua;
        std::unique_ptr<LuaUtil::UserdataSerializer> globalSerializer;
        std::unique_ptr<LuaUtil::UserdataSerializer> localSerializer;
        std::unique_ptr<MWLua::GlobalScripts> globalScripts;
        std::unique_ptr<MWLua::LuaEvents> events;
        LuaUtil::LuaStorage globalStorage;
        std::vector<LocalEntry> locals;
        MWLua::Context mwCtx{};
        MWScript::InterpreterContext* activeScoped = nullptr;
        MWScript::ExecutionContext expectedExecution{};
        mutable bool internalTransition = false;
        ScopedLuaResolver emptyResolver;
        uint64_t committedTick = 0;
        double simTime = 0.0;
        double gameTime = 0.0;
        std::vector<char> initialImage;
        std::vector<char> currentImage;

        struct InternalGuard
        {
            const Impl& self;
            bool prev;
            explicit InternalGuard(const Impl& s) : self(s), prev(s.internalTransition) { s.internalTransition = true; }
            ~InternalGuard() { self.internalTransition = prev; }
        };

        MWScript::ExecutionContext makeSharedExecution(uint64_t tickOrdinal) const
        {
            MWScript::ExecutionContext ctx;
            ctx.ownership = MWScript::ExecutionContext::Ownership::Shared;
            ctx.campaign = campaignId;
            ctx.physicalScope = 1;
            ctx.invocation = tickOrdinal + 1;
            ctx.validate();
            return ctx;
        }

        MWScript::ExecutionContext validateActive() const
        {
            if (internalTransition)
            {
                expectedExecution.validate();
                return expectedExecution;
            }
            require(activeScoped && activeScoped->getExecutionContext(), "Missing active server Lua execution context");
            const auto& actual = *activeScoped->getExecutionContext();
            actual.validate();
            require(actual == expectedExecution, "Server Lua execution context mismatch");
            return actual;
        }

        SnapshotData captureSnapshot() const
        {
            InternalGuard guard(*this);
            SnapshotData snap;
            snap.tick = committedTick;
            snap.simTime = simTime;
            snap.gameTime = gameTime;
            globalScripts->save(snap.globalScripts);
            snap.localScripts.reserve(locals.size());
            for (const auto& entry : locals)
            {
                ESM::LuaScripts localData;
                entry.scripts->save(localData);
                snap.localScripts.emplace_back(entry.binding.placement, std::move(localData));
            }
            snap.globalStorage = globalStorage.snapshot();
            snap.events = events->snapshot();
            return snap;
        }

        void applySnapshot(const SnapshotData& snap)
        {
            InternalGuard guard(*this);
            committedTick = snap.tick;
            simTime = snap.simTime;
            gameTime = snap.gameTime;
            expectedExecution = makeSharedExecution(snap.tick);
            globalStorage.restore(snap.globalStorage);
            events->restore(snap.events);
            globalScripts->load(snap.globalScripts);
            require(snap.localScripts.size() == locals.size(), "Local Lua instance count mismatch");
            for (size_t i = 0; i < locals.size(); ++i)
            {
                require(snap.localScripts[i].first == locals[i].binding.placement, "Local Lua placement mismatch");
                locals[i].scripts->load(snap.localScripts[i].second);
            }
        }

        std::vector<char> serializeState(uint64_t tickVal, double simVal, double gameVal) const
        {
            InternalGuard guard(*this);
            require(std::isfinite(simVal) && simVal >= 0.0 && std::isfinite(gameVal), "Nonfinite Lua clock");
            ESM::LuaScripts globalData;
            globalScripts->save(globalData);
            const std::string globalBytes = encodeLuaScripts(globalData);
            std::string storageBytes;
            lua->protectedCall([&](LuaUtil::LuaView& view) {
                storageBytes = globalStorage.save(view.sol());
            });
            const std::string eventsBytes = encodeLuaEvents(*events);

            std::vector<std::pair<uint64_t, std::string>> localBytes;
            localBytes.reserve(locals.size());
            for (const auto& entry : locals)
            {
                ESM::LuaScripts localData;
                entry.scripts->save(localData);
                localBytes.emplace_back(entry.binding.placement, encodeLuaScripts(localData));
            }

            std::vector<char> out;
            out.reserve(64 + globalBytes.size() + storageBytes.size() + eventsBytes.size() + locals.size() * 128);
            putWord(out, ImageMagic);
            for (auto b : identity.bytes) out.push_back(static_cast<char>(std::to_integer<unsigned char>(b)));
            putWord(out, tickVal);
            putWord(out, std::bit_cast<uint64_t>(simVal));
            putWord(out, std::bit_cast<uint64_t>(gameVal));
            putWord(out, globalBytes.size());
            out.insert(out.end(), globalBytes.begin(), globalBytes.end());
            putWord(out, storageBytes.size());
            out.insert(out.end(), storageBytes.begin(), storageBytes.end());
            putWord(out, eventsBytes.size());
            out.insert(out.end(), eventsBytes.begin(), eventsBytes.end());
            putWord(out, localBytes.size());
            for (const auto& [placement, data] : localBytes)
            {
                putWord(out, placement);
                putWord(out, data.size());
                out.insert(out.end(), data.begin(), data.end());
            }
            require(out.size() <= MaximumImageBytes, "Serialized Lua runtime image exceeds bound");
            return out;
        }
    };

    NativeLuaRuntime::NativeLuaRuntime(std::unique_ptr<Impl> impl) : mImpl(std::move(impl)) {}
    NativeLuaRuntime::~NativeLuaRuntime() = default;

    std::shared_ptr<NativeLuaRuntime> NativeLuaRuntime::admit(
        const MWWorld::ESMStore& store,
        const Files::PathContainer& dataPaths,
        const std::vector<std::string>& archives,
        const ToUTF8::StatelessUtf8Encoder& encoder,
        std::string_view contentFingerprint,
        uint64_t campaignId,
        std::span<const LuaBoundObject> boundObjects,
        CredentialCrypto& crypto)
    {
        const auto& rawCfg = store.getLuaScriptsCfg();
        if (rawCfg.mScripts.empty()) return nullptr;

        // Capability-gate .omwscripts entries: admit ONLY server-executable
        // GLOBAL/NPC/CONTAINER/CUSTOM scripts; ignore purely client-side
        // PLAYER/MENU/LOAD scripts.
        constexpr ESM::LuaScriptCfg::Flags ServerFlags = ESM::LuaScriptCfg::sGlobal
            | ESM::LuaScriptCfg::sCustom;
        constexpr ESM::LuaScriptCfg::Flags ClientOnlyFlags = ESM::LuaScriptCfg::sPlayer
            | ESM::LuaScriptCfg::sMenu | ESM::LuaScriptCfg::sLoad;

        ESM::LuaScriptsCfg serverCfg;
        for (const auto& entry : rawCfg.mScripts)
        {
            const bool hasServerType = std::ranges::any_of(entry.mTypes, [](uint32_t type) {
                return type == ESM::REC_NPC_ || type == ESM::REC_CONT;
            });
            const bool hasServerAttachment = (entry.mFlags & ServerFlags) != 0
                || hasServerType || !entry.mRecords.empty() || !entry.mRefs.empty();
            if (!hasServerAttachment) continue;
            require((entry.mFlags & ClientOnlyFlags) == 0,
                "Server Lua script mixes client-only PLAYER/MENU/LOAD flags with server flags");
            require(serverCfg.mScripts.size() < MaximumScripts, "Admitted server Lua script count exceeds bound");
            serverCfg.mScripts.push_back(entry);
        }
        if (serverCfg.mScripts.empty()) return nullptr;

        auto impl = std::make_unique<Impl>();
        impl->campaignId = campaignId;
        impl->admittedScripts = serverCfg.mScripts.size();
        MWClass::registerClasses();
        VFS::registerArchives(&impl->vfs, Files::Collections(dataPaths), archives, true, &encoder);

        // Hash every admitted .lua source file into the runtime identity digest.
        std::ostringstream binding;
        binding << "native-mwlua-runtime-1\n" << contentFingerprint << '\n' << campaignId << '\n';
        for (const auto& entry : serverCfg.mScripts)
        {
            const VFS::Path::Normalized scriptPath(entry.mScriptPath);
            require(impl->vfs.exists(scriptPath), "Admitted server Lua script file missing from VFS");
            auto stream = impl->vfs.get(scriptPath);
            std::string source((std::istreambuf_iterator<char>(*stream)), std::istreambuf_iterator<char>());
            require(!source.empty() && source.size() <= MaximumScriptBytes,
                "Admitted server Lua script empty or exceeds size bound");
            std::istringstream hashInput(source);
            const auto hash = Files::getHash(scriptPath.value(), hashInput);
            binding << scriptPath.value() << ':' << entry.mFlags << ':' << hash[0] << ':' << hash[1] << '\n';
        }

        impl->cfg.init(std::move(serverCfg), false);
        impl->lua = std::make_unique<LuaUtil::LuaState>(&impl->vfs, &impl->cfg);
        impl->globalSerializer = MWLua::createUserdataSerializer(false);
        impl->localSerializer = MWLua::createUserdataSerializer(true);

        impl->globalScripts = std::make_unique<MWLua::GlobalScripts>(impl->lua.get());
        impl->globalScripts->setSerializer(impl->globalSerializer.get());
        impl->globalScripts->setAutoStartConf(impl->cfg.getGlobalConf());
        impl->globalScripts->setValidator([raw = impl.get()] { (void)raw->validateActive(); });

        impl->events = std::make_unique<MWLua::LuaEvents>(*impl->globalScripts);
        impl->globalStorage.setActive(true);
        impl->globalStorage.setValidator([raw = impl.get()](bool readOnly) {
            const auto actual = raw->validateActive();
            require(readOnly || actual.ownership == MWScript::ExecutionContext::Ownership::Shared,
                "Non-shared Lua context attempted to mutate global storage");
        });

        // Attach LocalScripts ONLY for bound objects matched by admitted local script configs.
        std::vector<LuaBoundObject> sortedObjects(boundObjects.begin(), boundObjects.end());
        std::ranges::sort(sortedObjects, {}, &LuaBoundObject::placement);
        for (const auto& obj : sortedObjects)
        {
            if (obj.recordType != ESM::REC_NPC_ && obj.recordType != ESM::REC_CONT) continue;
            const auto localConf = impl->cfg.getLocalConf(obj.recordType, obj.record, obj.refNum);
            if (localConf.empty()) continue;
            require(impl->locals.size() < MaximumLocalObjects, "Admitted local Lua object budget exceeded");
            auto ref = std::make_unique<MWWorld::ManualRef>(store, obj.record);
            ref->getPtr().getCellRef().setRefNum(obj.refNum);
            auto local = std::make_unique<MWLua::LocalScripts>(impl->lua.get(), MWLua::LObject(ref->getPtr()));
            local->setSerializer(impl->localSerializer.get());
            local->setAutoStartConf(localConf);
            local->setValidator([raw = impl.get()] { (void)raw->validateActive(); });
            binding << "local:" << obj.placement << ':' << obj.record.serializeText() << '\n';
            impl->locals.push_back({obj, std::move(ref), std::move(local)});
        }

        const auto bindingText = binding.str();
        require(crypto.sha256(std::as_bytes(std::span(bindingText)), impl->identity),
            "Server Lua identity digest unavailable");

        impl->events->setScopedResolver(
            [raw = impl.get()](const std::optional<MWScript::ExecutionContext>& ctx, ESM::RefNum dest) -> MWLua::LocalScripts* {
                const auto active = raw->validateActive();
                require(!ctx || *ctx == active, "Local Lua event lost execution context");
                for (auto& entry : raw->locals)
                    if (entry.binding.refNum == dest) return entry.scripts.get();
                return nullptr;
            },
            [raw = impl.get()] { return raw->validateActive(); });

        impl->mwCtx.mType = MWLua::Context::Global;
        impl->mwCtx.mLua = impl->lua.get();
        impl->mwCtx.mSerializer = impl->globalSerializer.get();
        impl->mwCtx.mLuaEvents = impl->events.get();
        impl->mwCtx.mScopedContext = &impl->activeScoped;

        impl->lua->protectedCall([&](LuaUtil::LuaView& view) {
            LuaUtil::LuaStorage::initLuaBindings(view);
            impl->lua->addCommonPackage("openmw.async",
                LuaUtil::getAsyncPackageInitializer(view.sol(),
                    [raw = impl.get()] { return raw->simTime; },
                    [raw = impl.get()] { return raw->gameTime; }));
            MWLua::initObjectBindingsForGlobalScripts(impl->mwCtx);
            MWLua::initObjectBindingsForLocalScripts(impl->mwCtx);
            sol::table worldPkg(view.sol(), sol::create);
            worldPkg["mwscript"] = MWLua::initMWScriptBindings(impl->mwCtx);
            impl->globalScripts->addPackage("openmw.world", LuaUtil::makeReadOnly(worldPkg));
            impl->globalScripts->addPackage("openmw.storage",
                LuaUtil::LuaStorage::initGlobalPackage(view, &impl->globalStorage));
            for (auto& entry : impl->locals)
            {
                entry.scripts->addPackage("openmw.storage",
                    LuaUtil::LuaStorage::initLocalPackage(view, &impl->globalStorage));
            }
        });

        // Auto-start admitted scripts under explicit startup ExecutionContext.
        {
            impl->expectedExecution = impl->makeSharedExecution(0);
            MWScript::InterpreterContext initCtx(nullptr, impl->expectedExecution, store, impl->emptyResolver);
            impl->activeScoped = &initCtx;
            struct ClearActive { MWScript::InterpreterContext*& slot; ~ClearActive() { slot = nullptr; } } clear{impl->activeScoped};
            impl->globalScripts->addAutoStartedScripts();
            for (auto& entry : impl->locals)
                entry.scripts->addAutoStartedScripts();
            impl->initialImage = impl->serializeState(0, 0.0, 0.0);
            impl->currentImage = impl->initialImage;
        }

        Log(Debug::Info) << "Native MWLua runtime admitted: scripts=" << impl->admittedScripts
                         << " localObjects=" << impl->locals.size();
        return std::shared_ptr<NativeLuaRuntime>(new NativeLuaRuntime(std::move(impl)));
    }

    const CredentialDigest& NativeLuaRuntime::identity() const noexcept { return mImpl->identity; }
    size_t NativeLuaRuntime::admittedScriptCount() const noexcept { return mImpl->admittedScripts; }
    size_t NativeLuaRuntime::localObjectCount() const noexcept { return mImpl->locals.size(); }
    uint64_t NativeLuaRuntime::committedTick() const noexcept { return mImpl->committedTick; }
    std::vector<char> NativeLuaRuntime::initial() const { return mImpl->initialImage; }
    std::vector<char> NativeLuaRuntime::encodeCurrent() const { return mImpl->currentImage; }

    void NativeLuaRuntime::restore(std::span<const char> bytes)
    {
        require(!bytes.empty() && bytes.size() <= MaximumImageBytes, "Lua runtime image size outside bounds");
        // Preflight complete envelope before mutating live LuaState.
        size_t offset = 0;
        require(getWord(bytes, offset) == ImageMagic, "Lua runtime image magic mismatch");
        const auto digest = getSpan(bytes, offset, 32);
        require(std::equal(digest.begin(), digest.end(), reinterpret_cast<const char*>(mImpl->identity.bytes.data())),
            "Lua runtime content identity mismatch");
        const uint64_t tickVal = getWord(bytes, offset);
        const double simVal = std::bit_cast<double>(getWord(bytes, offset));
        const double gameVal = std::bit_cast<double>(getWord(bytes, offset));
        require(std::isfinite(simVal) && simVal >= 0.0 && std::isfinite(gameVal), "Restored Lua clock invalid");
        const auto globalLen = size_t(getWord(bytes, offset));
        const auto globalSpan = getSpan(bytes, offset, globalLen);
        const auto storageLen = size_t(getWord(bytes, offset));
        const auto storageSpan = getSpan(bytes, offset, storageLen);
        const auto eventsLen = size_t(getWord(bytes, offset));
        const auto eventsSpan = getSpan(bytes, offset, eventsLen);
        const auto localCount = size_t(getWord(bytes, offset));
        require(localCount == mImpl->locals.size(), "Restored local Lua object count mismatch");
        std::vector<std::pair<uint64_t, std::span<const char>>> localSpans;
        localSpans.reserve(localCount);
        for (size_t i = 0; i < localCount; ++i)
        {
            const uint64_t placement = getWord(bytes, offset);
            require(placement == mImpl->locals[i].binding.placement, "Restored local Lua placement mismatch");
            const auto len = size_t(getWord(bytes, offset));
            localSpans.emplace_back(placement, getSpan(bytes, offset, len));
        }
        require(offset == bytes.size(), "Trailing bytes in Lua runtime image");

        const auto globalData = decodeLuaScripts(globalSpan);
        std::vector<ESM::LuaScripts> localDatas;
        localDatas.reserve(localCount);
        for (const auto& [placement, span] : localSpans)
            localDatas.push_back(decodeLuaScripts(span));

        // Capture rollback point before installing restored state.
        const auto before = mImpl->captureSnapshot();
        const auto beforeImage = mImpl->currentImage;
        try
        {
            Impl::InternalGuard guard(*mImpl);
            mImpl->committedTick = tickVal;
            mImpl->simTime = simVal;
            mImpl->gameTime = gameVal;
            mImpl->expectedExecution = mImpl->makeSharedExecution(tickVal);
            mImpl->lua->protectedCall([&](LuaUtil::LuaView& view) {
                mImpl->globalStorage.clearTemporaryAndRemoveCallbacks();
                mImpl->globalStorage.load(view.sol(), std::string_view(storageSpan.data(), storageSpan.size()));
            });
            mImpl->events->clear();
            mImpl->lua->protectedCall([&](LuaUtil::LuaView& view) {
                decodeLuaEvents(*mImpl->events, view.sol(), eventsSpan, mImpl->globalSerializer.get());
            });
            mImpl->globalScripts->load(globalData);
            for (size_t i = 0; i < localCount; ++i)
                mImpl->locals[i].scripts->load(localDatas[i]);
            mImpl->currentImage.assign(bytes.begin(), bytes.end());
        }
        catch (...)
        {
            mImpl->applySnapshot(before);
            mImpl->currentImage = beforeImage;
            throw;
        }
    }

    NativeLuaRuntime::Prepared NativeLuaRuntime::prepareTick(std::span<const char> beforeImage,
        uint64_t tick, double deltaSeconds, double gameTimeSeconds,
        std::span<const uint64_t> activeCharacters, const MWWorld::ESMStore& content)
    {
        Prepared prepared;
        prepared.tick = tick;
        if (!std::isfinite(deltaSeconds) || deltaSeconds < 0.0 || deltaSeconds > 10.0
            || !std::isfinite(gameTimeSeconds))
        {
            prepared.diagnostic = "Server Lua tick timing outside bounds";
            return prepared;
        }
        if (beforeImage.size() != mImpl->currentImage.size()
            || !std::equal(beforeImage.begin(), beforeImage.end(), mImpl->currentImage.begin()))
        {
            try { restore(beforeImage); }
            catch (const std::exception& error)
            {
                prepared.diagnostic = error.what();
                return prepared;
            }
        }
        if (tick <= mImpl->committedTick && mImpl->committedTick != 0)
        {
            prepared.committed = true;
            prepared.executed = false;
            prepared.image = mImpl->currentImage;
            return prepared;
        }

        const auto beforeSnap = mImpl->captureSnapshot();
        auto rollback = [&] {
            mImpl->applySnapshot(beforeSnap);
            mImpl->activeScoped = nullptr;
        };

        try
        {
            mImpl->expectedExecution = mImpl->makeSharedExecution(tick);
            MWScript::InterpreterContext tickCtx(nullptr, mImpl->expectedExecution, content, mImpl->emptyResolver);
            mImpl->activeScoped = &tickCtx;

            mImpl->simTime += deltaSeconds;
            mImpl->gameTime = gameTimeSeconds;
            mImpl->committedTick = tick;

            // 1. Process due timers on the deterministic server clock.
            mImpl->globalScripts->processTimers(mImpl->simTime, mImpl->gameTime);
            for (auto& entry : mImpl->locals)
                entry.scripts->processTimers(mImpl->simTime, mImpl->gameTime);

            // 2. Dispatch deterministic server tick event with active player count, time & local objects.
            std::string payload;
            mImpl->lua->protectedCall([&](LuaUtil::LuaView& view) {
                sol::table data = view.newTable();
                data["tick"] = static_cast<double>(tick);
                data["dt"] = deltaSeconds;
                data["simTime"] = mImpl->simTime;
                data["gameTime"] = mImpl->gameTime;
                data["activePlayers"] = static_cast<double>(activeCharacters.size());
                sol::table objects = view.newTable();
                for (size_t i = 0; i < mImpl->locals.size(); ++i)
                    objects[i + 1] = MWLua::GObject(mImpl->locals[i].ref->getPtr());
                data["objects"] = objects;
                payload = LuaUtil::serialize(data, mImpl->globalSerializer.get());
            });
            mImpl->events->addGlobalEvent({"onServerTick", std::move(payload)});
            mImpl->events->finalizeEventBatch();
            mImpl->events->callEventHandlers();
            // Drain one local-hop batch emitted by global handlers.
            mImpl->events->finalizeEventBatch();
            mImpl->events->callEventHandlers();

            // 3. Serialize candidate state (catches unsavable values & size overflows BEFORE commit!).
            prepared.image = mImpl->serializeState(tick, mImpl->simTime, mImpl->gameTime);
            prepared.snapshot = std::make_shared<SnapshotData>(mImpl->captureSnapshot());
            prepared.committed = true;
            prepared.executed = true;
        }
        catch (const std::exception& error)
        {
            prepared.committed = false;
            prepared.executed = false;
            prepared.image.clear();
            prepared.snapshot.reset();
            prepared.diagnostic = std::string(error.what()).substr(0, 256);
        }

        // Always restore live state back to committed pre-tick snapshot until install() commits.
        rollback();
        return prepared;
    }

    void NativeLuaRuntime::install(Prepared& prepared)
    {
        require(prepared.committed && prepared.snapshot && !prepared.image.empty(),
            "Cannot install uncommitted server Lua state");
        mImpl->applySnapshot(*prepared.snapshot);
        mImpl->currentImage = prepared.image;
    }

    std::optional<std::string> NativeLuaRuntime::inspectGlobalStorageSection(
        std::string_view section, std::string_view key) const
    {
        const auto snap = mImpl->globalStorage.snapshot();
        const auto secIt = snap.find(section);
        if (secIt == snap.end()) return std::nullopt;
        const auto keyIt = secIt->second.mValues.find(key);
        if (keyIt == secIt->second.mValues.end()) return std::nullopt;
        std::optional<std::string> formatted;
        mImpl->lua->protectedCall([&](LuaUtil::LuaView& view) {
            const sol::object obj = LuaUtil::deserialize(view.sol(), keyIt->second);
            if (obj.is<std::string>()) formatted = obj.as<std::string>();
            else if (obj.is<double>()) formatted = std::to_string(obj.as<double>());
            else if (obj.is<bool>()) formatted = obj.as<bool>() ? "true" : "false";
        });
        return formatted;
    }

    std::optional<std::string> NativeLuaRuntime::inspectLocalScriptField(
        uint64_t placement, std::string_view key) const
    {
        Impl::InternalGuard guard(*mImpl);
        for (const auto& entry : mImpl->locals)
        {
            if (entry.binding.placement != placement) continue;
            ESM::LuaScripts saved;
            entry.scripts->save(saved);
            std::optional<std::string> formatted;
            mImpl->lua->protectedCall([&](LuaUtil::LuaView& view) {
                for (const auto& script : saved.mScripts)
                {
                    if (script.mData.empty()) continue;
                    const sol::object obj = LuaUtil::deserialize(view.sol(), script.mData, mImpl->localSerializer.get());
                    if (!obj.is<sol::table>()) continue;
                    const sol::object field = obj.as<sol::table>()[key];
                    if (field.is<std::string>()) { formatted = field.as<std::string>(); break; }
                    if (field.is<double>()) { formatted = std::to_string(field.as<double>()); break; }
                    if (field.is<bool>()) { formatted = field.as<bool>() ? "true" : "false"; break; }
                }
            });
            return formatted;
        }
        return std::nullopt;
    }
}
