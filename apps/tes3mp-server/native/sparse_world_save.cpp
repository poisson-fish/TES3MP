#include "sparse_world_save.hpp"
#include "door_codec.hpp"
#include "equipment_codec.hpp"
#include "equipment_session.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>

namespace TES3MP::Native
{
    namespace
    {
        constexpr size_t SectionCount = 8;
        // magic(8) + version(8) + hash(32) + 8 section lengths(64) = 112 bytes.
        constexpr size_t HeaderBytes = 8 + 8 + 32 + SectionCount * 8;

        void putU64(std::vector<char>& out, uint64_t v)
        {
            for (unsigned i = 0; i < 8; ++i)
                out.push_back(static_cast<char>(v >> (8 * i)));
        }
        void putI64(std::vector<char>& out, int64_t v) { putU64(out, std::bit_cast<uint64_t>(v)); }
        void putF32(std::vector<char>& out, float v)
        {
            if (!std::isfinite(v)) throw std::invalid_argument("Sparse save float non-finite");
            putU64(out, std::bit_cast<uint32_t>(v));
        }
        void putBytes(std::vector<char>& out, std::span<const char> data)
        {
            putU64(out, data.size());
            out.insert(out.end(), data.begin(), data.end());
        }
        void putString(std::vector<char>& out, std::string_view text)
        {
            if (text.size() > 65536) throw std::invalid_argument("Sparse save string exceeds bound");
            putU64(out, text.size());
            out.insert(out.end(), text.begin(), text.end());
        }
        void putRefId(std::vector<char>& out, const ESM::RefId& id)
        {
            putString(out, id.empty() ? std::string{} : id.serializeText());
        }
        void putCellId(std::vector<char>& out, const CellId& cell)
        {
            if (const auto* intr = cell.asInterior())
            {
                putU64(out, 0);
                putU64(out, intr->cellSpace().value());
                putI64(out, 0);
                putI64(out, 0);
            }
            else
            {
                const auto* ext = cell.asExterior();
                putU64(out, 1);
                putU64(out, ext->worldspace().value());
                putI64(out, ext->gridX());
                putI64(out, ext->gridY());
            }
        }
        void putTransform(std::vector<char>& out, const Transform& t)
        {
            putCellId(out, t.cell());
            putI64(out, t.position().x());
            putI64(out, t.position().y());
            putI64(out, t.position().z());
            putU64(out, t.orientation().x().value());
            putU64(out, t.orientation().y().value());
            putU64(out, t.orientation().z().value());
        }
        void putStats(std::vector<char>& out, const ActorCampaignCombat::Stats& stats)
        {
            for (const auto& row : stats)
                for (float v : row) putF32(out, v);
        }
        void putDeathEvents(std::vector<char>& out, std::span<const ActorDeathEvent> deaths)
        {
            if (deaths.size() > 1024) throw std::invalid_argument("Sparse save death history exceeds bound");
            putU64(out, deaths.size());
            for (const auto& d : deaths)
            {
                putU64(out, d.life); putU64(out, d.tick);
                putU64(out, d.killer); putU64(out, d.killerKind); putU64(out, d.killerLife);
            }
        }
        void putLife(std::vector<char>& out, const ActorCampaignLife& life)
        {
            putU64(out, life.generation);
            putU64(out, life.bornTick);
            putU64(out, life.respawnTick);
            putStats(out, life.spawnStats);
            putBytes(out, life.spawnActor);
            putBytes(out, life.spawnInventory);
            putDeathEvents(out, life.deaths);
        }
        void putMeleeSnap(std::vector<char>& out, const MeleeAnimation::Snapshot& s)
        {
            putU64(out, uint64_t(s.mPhase));
            putF32(out, s.mTime);
            putF32(out, s.mStrength);
            putU64(out, s.mReleased ? 1 : 0);
            putU64(out, s.mHit ? 1 : 0);
        }
        void putCast(std::vector<char>& out, const ActorCampaignCast& c)
        {
            putU64(out, c.actor); putU64(out, c.life); putU64(out, c.cast);
            putU64(out, c.sourceKind); putU64(out, c.source);
            putU64(out, c.targetKind); putU64(out, c.target);
            putU64(out, c.range); putU64(out, c.elapsed);
            putU64(out, c.phase); putU64(out, c.targetLife);
        }
        void putNeighborAttack(std::vector<char>& out, const ActorCampaignCombat::NeighborAttack& a)
        {
            putString(out, a.identity);
            putString(out, a.weapon);
            putMeleeSnap(out, a.state);
            putU64(out, a.target); putU64(out, a.action); putU64(out, a.source);
            putU64(out, a.direction); putU64(out, a.contact ? 1 : 0);
            putU64(out, a.targetKind); putU64(out, a.targetLife);
        }
        void putTimedEffects(std::vector<char>& out, std::span<const ActorCampaignTimedEffect> effects)
        {
            if (effects.size() > MaximumActorTimedEffects)
                throw std::invalid_argument("Sparse save timed effects exceed bound");
            putU64(out, effects.size());
            for (const auto& e : effects)
            {
                putU64(out, e.actor);
                putF32(out, e.magnitude);
                putU64(out, e.expiresTick);
                putU64(out, e.effectIndex); putU64(out, e.caster); putU64(out, e.source);
                putU64(out, e.sourceKind);
                putF32(out, e.resistance);
                putU64(out, e.startTick); putU64(out, e.durationTicks);
                putU64(out, e.argument); putU64(out, e.ordinal);
                putU64(out, e.casterKind); putU64(out, e.casterLife);
                putU64(out, e.beneficiary);
                putU64(out, e.equipmentApplied ? 1 : 0);
                for (const auto& b : e.boundItems)
                {
                    putU64(out, b.item.mIndex);
                    putI64(out, b.item.mContentFile);
                    putU64(out, b.previous.mIndex);
                    putI64(out, b.previous.mContentFile);
                    putRefId(out, b.previousRecord);
                    putI64(out, b.slot);
                }
            }
        }
        void putCorprus(std::vector<char>& out, std::span<const ActorCampaignCombat::PassiveCorprus> list)
        {
            if (list.size() > 256) throw std::invalid_argument("Sparse save corprus list exceeds bound");
            putU64(out, list.size());
            for (const auto& c : list)
            {
                putU64(out, c.actor); putU64(out, c.source); putU64(out, c.kind);
                putU64(out, c.nextMs); putU64(out, c.observedMs); putU64(out, c.worsenings);
            }
        }
        void putPassiveApps(std::vector<char>& out, std::span<const ActorCampaignCombat::PassiveApplication> list)
        {
            if (list.size() > 1024) throw std::invalid_argument("Sparse save passive applications exceed bound");
            putU64(out, list.size());
            for (const auto& p : list)
            {
                putU64(out, p.actor); putU64(out, p.source); putU64(out, p.kind);
                putU64(out, p.ordinal); putU64(out, p.startTick);
            }
        }
        void putConditions(std::vector<char>& out, std::span<const ActorCampaignCombat::ConditionSource> list)
        {
            if (list.size() > ActorCampaignCombat::MaximumConditionSources)
                throw std::invalid_argument("Sparse save condition list exceeds bound");
            putU64(out, list.size());
            for (const auto& c : list)
            {
                putU64(out, c.actor); putU64(out, c.source);
                putU64(out, c.nextWorseningMs); putU64(out, c.lastObservedMs); putU64(out, c.worsenings);
            }
        }
        void putActorAi(std::vector<char>& out, const ActorAiState& ai)
        {
            putU64(out, ai.placement);
            putI64(out, ai.hello); putI64(out, ai.fight);
            putI64(out, ai.flee); putI64(out, ai.alarm);
            putU64(out, ai.settingsInitialized ? 1 : 0);
            if (ai.packages.size() > MaximumActorAiPackages)
                throw std::invalid_argument("Sparse save AI package count exceeds bound");
            putU64(out, ai.packages.size());
            for (const auto& pkg : ai.packages)
            {
                putU64(out, uint64_t(pkg.kind));
                putU64(out, pkg.targetId);
                putU64(out, pkg.targetKind);
                putU64(out, pkg.targetLife);
                for (float v : pkg.destination) putF32(out, v);
                putRefId(out, pkg.destCell);
                putRefId(out, pkg.targetRecord);
                putRefId(out, pkg.spellId);
                putF32(out, pkg.durationHours);
                putF32(out, pkg.elapsedHours);
                putF32(out, pkg.faceYaw);
                putU64(out, pkg.repeat ? 1 : 0);
                putU64(out, pkg.fromScript ? 1 : 0);
                putU64(out, pkg.completed ? 1 : 0);
            }
            putU64(out, ai.fleeTarget);
            putU64(out, ai.fleeTargetKind);
            putU64(out, ai.fleeUntil);
            for (float v : ai.fleeDestination) putF32(out, v);
            putU64(out, ai.combatTarget);
            putU64(out, ai.combatTargetKind);
            putU64(out, ai.combatTargetLife);
            putU64(out, ai.attacked ? 1 : 0);
            putU64(out, ai.returnPost.has_value() ? 1 : 0);
            if (ai.returnPost)
                for (float v : *ai.returnPost) putF32(out, v);
            if (ai.hostileActors.size() > MaximumActorHostilePeers)
                throw std::invalid_argument("Sparse save hostile actors exceed bound");
            putU64(out, ai.hostileActors.size());
            for (uint64_t h : ai.hostileActors) putU64(out, h);
            if (ai.players.size() > MaximumActorAiPerPlayer)
                throw std::invalid_argument("Sparse save per-player AI state exceeds bound");
            putU64(out, ai.players.size());
            for (const auto& pp : ai.players)
            {
                putU64(out, pp.player);
                putI64(out, pp.crimeId);
                putI64(out, pp.dispositionDelta);
                putI64(out, pp.tempDisposition);
                putI64(out, pp.fightBoost);
                putU64(out, pp.friendlyHits);
                putU64(out, pp.alarmed ? 1 : 0);
                putU64(out, pp.attackedBy ? 1 : 0);
                putU64(out, pp.pursuing ? 1 : 0);
                putU64(out, pp.greeted ? 1 : 0);
                putI64(out, pp.awarenessRoll);
                putU64(out, pp.awarenessUntilTick);
                putU64(out, pp.lastHelloTick);
            }
            putU64(out, ai.torchEquipped ? 1 : 0);
            putU64(out, ai.authoredSeeded ? 1 : 0);
        }

        struct Reader
        {
            std::span<const char> bytes;
            size_t offset = 0;

            size_t remaining() const noexcept { return bytes.size() - offset; }
            uint64_t u64()
            {
                if (remaining() < 8) throw std::invalid_argument("Truncated sparse save u64");
                uint64_t v = 0;
                for (unsigned i = 0; i < 8; ++i)
                    v |= uint64_t(uint8_t(bytes[offset++])) << (8 * i);
                return v;
            }
            int64_t i64() { return std::bit_cast<int64_t>(u64()); }
            float f32()
            {
                const uint64_t raw = u64();
                if (raw > UINT32_MAX) throw std::invalid_argument("Invalid sparse save float bits");
                const float v = std::bit_cast<float>(uint32_t(raw));
                if (!std::isfinite(v)) throw std::invalid_argument("Non-finite sparse save float");
                return v;
            }
            bool flag()
            {
                const uint64_t v = u64();
                if (v > 1) throw std::invalid_argument("Invalid sparse save boolean");
                return v != 0;
            }
            std::span<const char> take(size_t n)
            {
                if (n > remaining()) throw std::invalid_argument("Truncated sparse save span");
                auto s = bytes.subspan(offset, n);
                offset += n;
                return s;
            }
            std::vector<char> byteVec(size_t limit)
            {
                const uint64_t n = u64();
                if (n > limit || n > remaining()) throw std::invalid_argument("Sparse save blob exceeds bound");
                auto s = take(size_t(n));
                return { s.begin(), s.end() };
            }
            std::string str(size_t limit = 65536)
            {
                const uint64_t n = u64();
                if (n > limit || n > remaining()) throw std::invalid_argument("Sparse save string exceeds bound");
                auto s = take(size_t(n));
                return { s.data(), s.size() };
            }
            ESM::RefId refId()
            {
                const auto text = str(1024);
                return text.empty() ? ESM::RefId{} : ESM::RefId::deserializeText(text);
            }
            CellId cellId()
            {
                const uint64_t kind = u64();
                const uint64_t spaceRaw = u64();
                const int64_t gx = i64();
                const int64_t gy = i64();
                const auto space = CellSpaceId::fromValue(spaceRaw);
                if (!space) throw std::invalid_argument("Sparse save cell space invalid");
                if (kind == 0)
                {
                    if (gx != 0 || gy != 0) throw std::invalid_argument("Sparse save interior coordinates non-zero");
                    return CellId::interior(*space);
                }
                if (kind == 1)
                {
                    if (gx < INT32_MIN || gx > INT32_MAX || gy < INT32_MIN || gy > INT32_MAX)
                        throw std::invalid_argument("Sparse save exterior coordinates out of range");
                    return CellId::exterior(*space, int32_t(gx), int32_t(gy));
                }
                throw std::invalid_argument("Sparse save cell kind invalid");
            }
            Transform transform()
            {
                const auto cell = cellId();
                const int64_t x = i64(), y = i64(), z = i64();
                const uint64_t rx = u64(), ry = u64(), rz = u64();
                if (rx > UINT32_MAX || ry > UINT32_MAX || rz > UINT32_MAX)
                    throw std::invalid_argument("Sparse save orientation out of range");
                return Transform(cell, Position3(x, y, z),
                    Orientation3(Turn32::fromValue(uint32_t(rx)), Turn32::fromValue(uint32_t(ry)),
                        Turn32::fromValue(uint32_t(rz))));
            }
            ActorCampaignCombat::Stats stats()
            {
                ActorCampaignCombat::Stats s{};
                for (auto& row : s)
                    for (float& v : row) v = f32();
                return s;
            }
            std::vector<ActorDeathEvent> deathEvents()
            {
                const uint64_t n = u64();
                if (n > 1024 || n > remaining() / 40) throw std::invalid_argument("Sparse save deaths invalid");
                std::vector<ActorDeathEvent> out;
                out.reserve(size_t(n));
                for (uint64_t i = 0; i < n; ++i)
                    out.push_back({ u64(), u64(), u64(), u64(), u64() });
                return out;
            }
            uint32_t u32(uint64_t limit = UINT32_MAX)
            {
                const uint64_t v = u64();
                if (v > limit) throw std::invalid_argument("Sparse save u32 field out of range");
                return uint32_t(v);
            }
            ActorCampaignLife life()
            {
                ActorCampaignLife l;
                l.generation = u64();
                if (l.generation == 0 || l.generation > UINT32_MAX)
                    throw std::invalid_argument("Sparse save life generation out of range");
                l.bornTick = u64();
                l.respawnTick = u64();
                l.spawnStats = stats();
                l.spawnActor = byteVec(MaximumActorSceneImageBytes);
                l.spawnInventory = byteVec(MaxEquipmentBytes);
                l.deaths = deathEvents();
                return l;
            }
            MeleeAnimation::Snapshot meleeSnap()
            {
                MeleeAnimation::Snapshot s;
                const uint64_t ph = u64();
                if (ph > uint64_t(MeleeAnimation::Phase::Complete))
                    throw std::invalid_argument("Sparse save melee phase invalid");
                s.mPhase = static_cast<MeleeAnimation::Phase>(ph);
                s.mTime = f32();
                s.mStrength = f32();
                s.mReleased = flag();
                s.mHit = flag();
                return s;
            }
            ActorCampaignCast cast()
            {
                ActorCampaignCast c;
                c.actor = u64(); c.life = u64(); c.cast = u64();
                c.sourceKind = u64(); c.source = u64();
                c.targetKind = u64(); c.target = u64();
                c.range = u64(); c.elapsed = u64();
                c.phase = u64(); c.targetLife = u64();
                if (c.sourceKind > 1 || c.targetKind > 4 || c.range > 2 || c.phase > 5 || c.elapsed > 1800)
                    throw std::invalid_argument("Sparse save cast fields out of range");
                return c;
            }
            ActorCampaignCombat::NeighborAttack neighborAttack()
            {
                ActorCampaignCombat::NeighborAttack a;
                a.identity = str(512);
                a.weapon = str(512);
                a.state = meleeSnap();
                a.target = u64(); a.action = u64(); a.source = u64();
                a.direction = u64(); a.contact = flag();
                a.targetKind = u64(); a.targetLife = u64();
                if (a.direction > 2 || a.targetKind > 2)
                    throw std::invalid_argument("Sparse save neighbor attack fields out of range");
                return a;
            }
            std::vector<ActorCampaignTimedEffect> timedEffects()
            {
                const uint64_t n = u64();
                if (n > MaximumActorTimedEffects || n > remaining() / (26 * 8))
                    throw std::invalid_argument("Sparse save timed effects count invalid");
                std::vector<ActorCampaignTimedEffect> out;
                out.reserve(size_t(n));
                for (uint64_t i = 0; i < n; ++i)
                {
                    ActorCampaignTimedEffect e;
                    e.actor = u64(); e.magnitude = f32(); e.expiresTick = u64();
                    e.effectIndex = u64(); e.caster = u64(); e.source = u64();
                    e.sourceKind = u64(); e.resistance = f32();
                    if (e.effectIndex >= ESM::MagicEffect::Length || e.sourceKind > 5)
                        throw std::invalid_argument("Sparse save timed effect index or kind out of range");
                    e.startTick = u64(); e.durationTicks = u64();
                    e.argument = u64(); e.ordinal = u64();
                    e.casterKind = u64(); e.casterLife = u64();
                    e.beneficiary = u64(); e.equipmentApplied = flag();
                    for (auto& b : e.boundItems)
                    {
                        const uint64_t idx = u64();
                        const int64_t cf = i64();
                        const uint64_t pidx = u64();
                        const int64_t pcf = i64();
                        auto prevRec = refId();
                        const int64_t sl = i64();
                        if (idx > UINT32_MAX || pidx > UINT32_MAX || cf < INT32_MIN || cf > INT32_MAX
                            || pcf < INT32_MIN || pcf > INT32_MAX || sl < INT32_MIN || sl > INT32_MAX)
                            throw std::invalid_argument("Sparse save bound item out of range");
                        b.item = { uint32_t(idx), int32_t(cf) };
                        b.previous = { uint32_t(pidx), int32_t(pcf) };
                        b.previousRecord = std::move(prevRec);
                        b.slot = int(sl);
                    }
                    out.push_back(std::move(e));
                }
                return out;
            }
            std::vector<ActorCampaignCombat::PassiveCorprus> corprus()
            {
                const uint64_t n = u64();
                if (n > 256 || n > remaining() / 48) throw std::invalid_argument("Sparse save corprus invalid");
                std::vector<ActorCampaignCombat::PassiveCorprus> out;
                out.reserve(size_t(n));
                for (uint64_t i = 0; i < n; ++i)
                    out.push_back({ u64(), u64(), u64(), u64(), u64(), u64() });
                return out;
            }
            std::vector<ActorCampaignCombat::PassiveApplication> passiveApps()
            {
                const uint64_t n = u64();
                if (n > 1024 || n > remaining() / 40) throw std::invalid_argument("Sparse save passive apps invalid");
                std::vector<ActorCampaignCombat::PassiveApplication> out;
                out.reserve(size_t(n));
                for (uint64_t i = 0; i < n; ++i)
                    out.push_back({ u64(), u64(), u64(), u64(), u64() });
                return out;
            }
            std::vector<ActorCampaignCombat::ConditionSource> conditions()
            {
                const uint64_t n = u64();
                if (n > ActorCampaignCombat::MaximumConditionSources || n > remaining() / 40)
                    throw std::invalid_argument("Sparse save conditions invalid");
                std::vector<ActorCampaignCombat::ConditionSource> out;
                out.reserve(size_t(n));
                for (uint64_t i = 0; i < n; ++i)
                    out.push_back({ u64(), u64(), u64(), u64(), u64() });
                return out;
            }
            ActorAiState actorAi()
            {
                ActorAiState ai;
                ai.placement = u64();
                const int64_t h = i64(), fi = i64(), fl = i64(), al = i64();
                if (h < -1000 || h > 1000 || fi < -1000 || fi > 1000 || fl < -1000 || fl > 1000 || al < -1000 || al > 1000)
                    throw std::invalid_argument("Sparse save AI settings out of range");
                ai.hello = int32_t(h); ai.fight = int32_t(fi); ai.flee = int32_t(fl); ai.alarm = int32_t(al);
                ai.settingsInitialized = flag();
                const uint64_t pkgCount = u64();
                if (pkgCount > MaximumActorAiPackages)
                    throw std::invalid_argument("Sparse save AI package count exceeds bound");
                ai.packages.reserve(size_t(pkgCount));
                for (uint64_t i = 0; i < pkgCount; ++i)
                {
                    AiPackageEntry pkg;
                    const uint64_t kind = u64();
                    if (kind > uint64_t(AiPackageKind::AvoidDoor))
                        throw std::invalid_argument("Sparse save AI package kind out of range");
                    pkg.kind = static_cast<AiPackageKind>(kind);
                    pkg.targetId = u64();
                    const uint64_t tk = u64();
                    if (tk > 2) throw std::invalid_argument("Sparse save AI package targetKind out of range");
                    pkg.targetKind = uint8_t(tk);
                    pkg.targetLife = u64();
                    for (float& v : pkg.destination) v = f32();
                    pkg.destCell = refId();
                    pkg.targetRecord = refId();
                    pkg.spellId = refId();
                    pkg.durationHours = f32();
                    pkg.elapsedHours = f32();
                    pkg.faceYaw = f32();
                    pkg.repeat = flag();
                    pkg.fromScript = flag();
                    pkg.completed = flag();
                    ai.packages.push_back(std::move(pkg));
                }
                ai.fleeTarget = u64();
                const uint64_t ftk = u64();
                if (ftk > 2) throw std::invalid_argument("Sparse save fleeTargetKind out of range");
                ai.fleeTargetKind = uint8_t(ftk);
                ai.fleeUntil = u64();
                for (float& v : ai.fleeDestination) v = f32();
                ai.combatTarget = u64();
                const uint64_t ctk = u64();
                if (ctk > 2) throw std::invalid_argument("Sparse save combatTargetKind out of range");
                ai.combatTargetKind = uint8_t(ctk);
                ai.combatTargetLife = u64();
                ai.attacked = flag();
                if (flag())
                {
                    std::array<float, 3> post{};
                    for (float& v : post) v = f32();
                    ai.returnPost = post;
                }
                const uint64_t hostileCount = u64();
                if (hostileCount > MaximumActorHostilePeers || hostileCount > remaining() / 8)
                    throw std::invalid_argument("Sparse save hostile actors count invalid");
                ai.hostileActors.reserve(size_t(hostileCount));
                for (uint64_t i = 0; i < hostileCount; ++i)
                    ai.hostileActors.push_back(u64());
                const uint64_t ppCount = u64();
                if (ppCount > MaximumActorAiPerPlayer)
                    throw std::invalid_argument("Sparse save per-player AI count exceeds bound");
                ai.players.reserve(size_t(ppCount));
                for (uint64_t i = 0; i < ppCount; ++i)
                {
                    PerPlayerAiState pp;
                    pp.player = u64();
                    const int64_t cid = i64(), dd = i64(), td = i64(), fb = i64();
                    if (cid < INT32_MIN || cid > INT32_MAX || dd < -1000 || dd > 1000
                        || td < -1000 || td > 1000 || fb < -1000 || fb > 1000)
                        throw std::invalid_argument("Sparse save per-player AI values out of range");
                    pp.crimeId = int32_t(cid);
                    pp.dispositionDelta = int32_t(dd);
                    pp.tempDisposition = int32_t(td);
                    pp.fightBoost = int32_t(fb);
                    pp.friendlyHits = uint8_t(u32(255));
                    pp.alarmed = flag();
                    pp.attackedBy = flag();
                    pp.pursuing = flag();
                    pp.greeted = flag();
                    const int64_t aw = i64();
                    if (aw < -1 || aw > 100) throw std::invalid_argument("Sparse save awarenessRoll out of range");
                    pp.awarenessRoll = int32_t(aw);
                    pp.awarenessUntilTick = u64();
                    pp.lastHelloTick = u64();
                    ai.players.push_back(pp);
                }
                ai.torchEquipped = flag();
                ai.authoredSeeded = flag();
                return ai;
            }
        };

        std::vector<char> encodePlayersSection(std::span<const SavedPlayerState> players)
        {
            if (players.size() > MaxEquipmentActors)
                throw std::invalid_argument("Sparse save player count invalid");
            std::vector<char> out;
            putU64(out, players.size());
            for (const auto& p : players)
            {
                putU64(out, p.playerId);
                putBytes(out, p.inventoryBytes);
                putBytes(out, p.characterProfileBytes);
                putString(out, p.characterResources);

                putU64(out, p.life.player);
                putU64(out, p.life.generation);
                putU64(out, p.life.bornTick);
                putU64(out, p.life.respawnTick);
                putU64(out, p.life.spawn.has_value() ? 1 : 0);
                if (p.life.spawn) putTransform(out, *p.life.spawn);
                putStats(out, p.life.spawnStats);
                putDeathEvents(out, p.life.deaths);

                putU64(out, p.ai.factions.size());
                for (const auto& f : p.ai.factions)
                {
                    putRefId(out, f.id);
                    putI64(out, f.rank);
                    putU64(out, f.expelled ? 1 : 0);
                }
                putI64(out, p.ai.bounty);
                putI64(out, p.ai.crimeDisposition);
                putU64(out, p.ai.drawState);
                putU64(out, p.ai.werewolf ? 1 : 0);
                putU64(out, p.ai.knownWerewolf ? 1 : 0);
                putU64(out, p.ai.normalSkills.has_value() ? 1 : 0);
                if (p.ai.normalSkills)
                    for (float v : *p.ai.normalSkills) putF32(out, v);
                putU64(out, p.ai.normalAttributes.has_value() ? 1 : 0);
                if (p.ai.normalAttributes)
                    for (float v : *p.ai.normalAttributes) putF32(out, v);
                putU64(out, p.ai.engagements.size());
                for (const auto& e : p.ai.engagements)
                {
                    putU64(out, e.witness); putU64(out, e.tick); putI64(out, e.fight);
                }
                putRefId(out, p.ai.selectedSpell);
                putU64(out, p.ai.selectedEnchantedItem);
                putU64(out, p.ai.mark.has_value() ? 1 : 0);
                if (p.ai.mark) putTransform(out, *p.ai.mark);
                putI64(out, p.ai.currentCrimeId);
                putI64(out, p.ai.paidCrimeId);
                if (p.ai.stolenItems.size() > MaximumStolenItemEntries)
                    throw std::invalid_argument("Sparse save stolen items exceed bound");
                putU64(out, p.ai.stolenItems.size());
                for (const auto& si : p.ai.stolenItems)
                {
                    putRefId(out, si.itemId);
                    putRefId(out, si.ownerId);
                    putU64(out, si.count);
                }
                putU64(out, p.ai.activeArrest.has_value() ? 1 : 0);
                if (p.ai.activeArrest)
                {
                    putU64(out, p.ai.activeArrest->guardPlacement);
                    putU64(out, p.ai.activeArrest->guardLife);
                    putU64(out, p.ai.activeArrest->startedTick);
                    putI64(out, p.ai.activeArrest->bountyAtStart);
                    putU64(out, p.ai.activeArrest->dialoguePushed ? 1 : 0);
                }

                putStats(out, p.stats);
                putU64(out, p.knockedDown ? 1 : 0);
                putU64(out, p.knockoutFrame);
                putU64(out, p.hitKnockdown ? 1 : 0);
                putU64(out, p.hitRecoveryTicks);
                putU64(out, p.bodyAction);
                putU64(out, p.hitGroup);
                putU64(out, p.deathBody.action);
                putU64(out, p.deathBody.group);
                putU64(out, p.deathBody.frame);
                putU64(out, p.swing.has_value() ? 1 : 0);
                if (p.swing)
                {
                    const auto& s = *p.swing;
                    putU64(out, s.command); putU64(out, s.source); putU64(out, s.targetLife);
                    putU64(out, s.direction); putU64(out, s.interruption);
                    putF32(out, s.strength);
                    putString(out, s.weapon); putString(out, s.identity);
                    putMeleeSnap(out, s.state);
                    putU64(out, s.ammunition); putString(out, s.ammoRecord);
                    putU64(out, s.target);
                    putU64(out, s.targetKind);
                    for (float v : s.aim) putF32(out, v);
                }
                putU64(out, p.cast.has_value() ? 1 : 0);
                if (p.cast) putCast(out, *p.cast);
                putString(out, p.castResource);
                putTimedEffects(out, p.timedEffects);
                putCorprus(out, p.passiveCorprus);
                putPassiveApps(out, p.passiveApplications);
                putConditions(out, p.conditions);
            }
            return out;
        }

        std::vector<SavedPlayerState> decodePlayersSection(std::span<const char> bytes)
        {
            Reader r{ bytes };
            const uint64_t count = r.u64();
            if (count > MaxEquipmentActors)
                throw std::invalid_argument("Sparse save player count invalid");
            std::vector<SavedPlayerState> out;
            out.reserve(size_t(count));
            std::set<uint64_t> seen;
            for (uint64_t i = 0; i < count; ++i)
            {
                SavedPlayerState p;
                p.playerId = r.u64();
                if (!p.playerId || !seen.insert(p.playerId).second)
                    throw std::invalid_argument("Sparse save duplicate or zero playerId");
                p.inventoryBytes = r.byteVec(MaxEquipmentBytes);
                p.characterProfileBytes = r.byteVec(65536);
                p.characterResources = r.str(65536);

                p.life.player = r.u64();
                p.life.generation = r.u64();
                p.life.bornTick = r.u64();
                p.life.respawnTick = r.u64();
                if (r.flag()) p.life.spawn = r.transform();
                p.life.spawnStats = r.stats();
                p.life.deaths = r.deathEvents();

                const uint64_t fCount = r.u64();
                if (fCount > 256) throw std::invalid_argument("Sparse save faction count exceeds bound");
                p.ai.factions.reserve(size_t(fCount));
                for (uint64_t f = 0; f < fCount; ++f)
                {
                    auto fid = r.refId();
                    const int64_t rank = r.i64();
                    if (rank < INT32_MIN || rank > INT32_MAX) throw std::invalid_argument("Faction rank out of range");
                    p.ai.factions.push_back({ std::move(fid), int(rank), r.flag() });
                }
                const int64_t bounty = r.i64(), crimeDisp = r.i64();
                if (bounty < INT32_MIN || bounty > INT32_MAX || crimeDisp < INT32_MIN || crimeDisp > INT32_MAX)
                    throw std::invalid_argument("Sparse save crime stats out of range");
                p.ai.bounty = int(bounty);
                p.ai.crimeDisposition = int(crimeDisp);
                p.ai.drawState = r.u64();
                p.ai.werewolf = r.flag();
                p.ai.knownWerewolf = r.flag();
                if (r.flag())
                {
                    p.ai.normalSkills.emplace();
                    for (float& v : *p.ai.normalSkills) v = r.f32();
                }
                if (r.flag())
                {
                    p.ai.normalAttributes.emplace();
                    for (float& v : *p.ai.normalAttributes) v = r.f32();
                }
                const uint64_t eCount = r.u64();
                if (eCount > 512) throw std::invalid_argument("Sparse save engagement count exceeds bound");
                p.ai.engagements.reserve(size_t(eCount));
                for (uint64_t e = 0; e < eCount; ++e)
                {
                    const uint64_t witness = r.u64(), tick = r.u64();
                    const int64_t fight = r.i64();
                    if (fight < INT32_MIN || fight > INT32_MAX) throw std::invalid_argument("Engagement fight out of range");
                    p.ai.engagements.push_back({ witness, tick, int(fight) });
                }
                p.ai.selectedSpell = r.refId();
                p.ai.selectedEnchantedItem = r.u64();
                if (r.flag()) p.ai.mark = r.transform();
                {
                    const int64_t curCrime = r.i64(), paidCrime = r.i64();
                    if (curCrime < INT32_MIN || curCrime > INT32_MAX || paidCrime < INT32_MIN || paidCrime > INT32_MAX)
                        throw std::invalid_argument("Sparse save crime ids out of range");
                    p.ai.currentCrimeId = int32_t(curCrime);
                    p.ai.paidCrimeId = int32_t(paidCrime);
                    const uint64_t stolenCount = r.u64();
                    if (stolenCount > MaximumStolenItemEntries)
                        throw std::invalid_argument("Sparse save stolen items exceed bound");
                    p.ai.stolenItems.reserve(size_t(stolenCount));
                    for (uint64_t s = 0; s < stolenCount; ++s)
                    {
                        StolenItemEntry entry;
                        entry.itemId = r.refId();
                        entry.ownerId = r.refId();
                        entry.count = r.u32();
                        p.ai.stolenItems.push_back(std::move(entry));
                    }
                    if (r.flag())
                    {
                        ActiveArrestSession ar;
                        ar.guardPlacement = r.u64();
                        ar.guardLife = r.u64();
                        ar.startedTick = r.u64();
                        const int64_t b = r.i64();
                        if (b < 0 || b > 10'000'000) throw std::invalid_argument("Sparse save arrest bounty out of range");
                        ar.bountyAtStart = int32_t(b);
                        ar.dialoguePushed = r.flag();
                        p.ai.activeArrest = ar;
                    }
                }

                p.stats = r.stats();
                p.knockedDown = r.flag();
                p.knockoutFrame = r.u32(1800);
                p.hitKnockdown = r.flag();
                p.hitRecoveryTicks = r.u32(1800);
                p.bodyAction = r.u64();
                p.hitGroup = r.u64();
                p.deathBody.action = r.u64();
                p.deathBody.group = r.u32(16);
                p.deathBody.frame = r.u32(1800);
                if (r.flag())
                {
                    PlayerSwing s;
                    s.command = r.u64(); s.source = r.u64(); s.targetLife = r.u64();
                    s.direction = r.u64(); s.interruption = r.u64();
                    if (s.direction > 2 || s.interruption > 4)
                        throw std::invalid_argument("Sparse save player swing fields out of range");
                    s.strength = r.f32();
                    s.weapon = r.str(512); s.identity = r.str(512);
                    s.state = r.meleeSnap();
                    s.ammunition = r.u64(); s.ammoRecord = r.str(512);
                    s.target = r.u64();
                    s.targetKind = r.u64();
                    if (s.targetKind != 1 && s.targetKind != 2)
                        throw std::invalid_argument("Sparse save player swing targetKind out of range");
                    for (float& v : s.aim) v = r.f32();
                    p.swing = std::move(s);
                }
                if (r.flag()) p.cast = r.cast();
                p.castResource = r.str(1024);
                p.timedEffects = r.timedEffects();
                p.passiveCorprus = r.corprus();
                p.passiveApplications = r.passiveApps();
                p.conditions = r.conditions();
                out.push_back(std::move(p));
            }
            if (r.remaining() != 0) throw std::invalid_argument("Trailing bytes in sparse save players section");
            return out;
        }

        std::vector<char> encodeGlobalSection(const SparseGlobalState& g)
        {
            std::vector<char> out;
            putU64(out, g.tick);
            putU64(out, g.registryRevision);
            putU64(out, g.lastGeneratedRefNum.mIndex);
            putI64(out, g.lastGeneratedRefNum.mContentFile);
            putU64(out, g.combatRng);
            putU64(out, g.powerClockMs);
            putU64(out, g.levitationEnabled ? 1 : 0);
            putU64(out, g.teleportingEnabled ? 1 : 0);
            for (float v : g.primaryVelocity) putF32(out, v);
            putU64(out, g.primaryMelee.has_value() ? 1 : 0);
            if (g.primaryMelee)
            {
                putString(out, g.primaryMelee->identity);
                putMeleeSnap(out, g.primaryMelee->state);
                putU64(out, g.primaryMelee->target);
                putU64(out, g.primaryMelee->targetLife);
                putU64(out, g.primaryMelee->contact ? 1 : 0);
            }
            putU64(out, g.primaryCast.has_value() ? 1 : 0);
            if (g.primaryCast) putCast(out, *g.primaryCast);
            putString(out, g.primaryCastResource);
            putU64(out, g.primaryNpcAction);
            putU64(out, g.primaryNpcTargetLife);
            putU64(out, g.fleeTarget);
            putU64(out, g.fleeUntil);
            for (float v : g.fleeDestination) putF32(out, v);

            if (g.powers.size() > ActorCampaignCombat::MaximumPowerUses)
                throw std::invalid_argument("Sparse save power count exceeds bound");
            putU64(out, g.powers.size());
            for (const auto& pw : g.powers)
            {
                putU64(out, pw.actor); putU64(out, pw.source); putU64(out, pw.expiresMs);
            }

            if (g.arrows.size() > MaximumActorProjectiles)
                throw std::invalid_argument("Sparse save arrow count exceeds bound");
            putU64(out, g.arrows.size());
            for (const auto& a : g.arrows)
            {
                putU64(out, a.caster); putU64(out, a.command); putU64(out, a.source);
                putU64(out, a.ammunition); putU64(out, a.target); putU64(out, a.targetLife);
                putU64(out, a.releaseTick); putF32(out, a.strength);
                putString(out, a.weapon); putString(out, a.ammoRecord);
                for (float v : a.position) putF32(out, v);
                for (float v : a.direction) putF32(out, v);
                for (float v : a.velocity) putF32(out, v);
                putF32(out, a.condition);
                putU64(out, a.steps); putU64(out, a.terminal);
                putU64(out, a.casterKind); putU64(out, a.casterLife); putU64(out, a.targetKind);
                putU64(out, a.cell.has_value() ? 1 : 0);
                if (a.cell) putCellId(out, *a.cell);
            }

            if (g.projectiles.size() > MaximumActorProjectiles)
                throw std::invalid_argument("Sparse save projectile count exceeds bound");
            putU64(out, g.projectiles.size());
            for (const auto& p : g.projectiles)
            {
                putU64(out, p.caster); putU64(out, p.source); putU64(out, p.target);
                putU64(out, p.generation); putU64(out, p.expiresTick);
                putU64(out, p.sourceKind); putU64(out, p.effectSource);
                for (float v : p.position) putF32(out, v);
                for (float v : p.step) putF32(out, v);
                putU64(out, p.targetKind); putU64(out, p.commandId);
                putU64(out, p.casterKind); putU64(out, p.casterLife);
                putU64(out, p.cell.has_value() ? 1 : 0);
                if (p.cell) putCellId(out, *p.cell);
            }

            if (g.dynamicActorStates.size() > 256)
                throw std::invalid_argument("Sparse save dynamic actor state count exceeds bound");
            putU64(out, g.dynamicActorStates.size());
            for (const auto& d : g.dynamicActorStates)
            {
                putU64(out, d.actorId);
                putBytes(out, d.inventoryBytes);
                putStats(out, d.stats);
                putLife(out, d.life);
                putBytes(out, d.actorSceneImage);
                putU64(out, d.knockedDown ? 1 : 0);
                putU64(out, d.knockoutFrame);
                putU64(out, d.hitKnockdown ? 1 : 0);
                putU64(out, d.hitRecoveryTicks);
                putU64(out, d.bodyAction);
                putU64(out, d.hitGroup);
                putU64(out, d.deathBody.action);
                putU64(out, d.deathBody.group);
                putU64(out, d.deathBody.frame);
                putU64(out, d.attack.has_value() ? 1 : 0);
                if (d.attack) putNeighborAttack(out, *d.attack);
                putTimedEffects(out, d.timedEffects);
                putActorAi(out, d.ai);
            }
            return out;
        }

        SparseGlobalState decodeGlobalSection(std::span<const char> bytes)
        {
            Reader r{ bytes };
            SparseGlobalState g;
            g.tick = r.u64();
            g.registryRevision = r.u64();
            const uint64_t refIdx = r.u64();
            const int64_t refFile = r.i64();
            if (refIdx > UINT32_MAX || refFile < INT32_MIN || refFile > INT32_MAX)
                throw std::invalid_argument("Sparse save lastGeneratedRefNum out of range");
            g.lastGeneratedRefNum = { uint32_t(refIdx), int32_t(refFile) };
            g.combatRng = r.u32();
            g.powerClockMs = r.u64();
            g.levitationEnabled = r.flag();
            g.teleportingEnabled = r.flag();
            for (float& v : g.primaryVelocity) v = r.f32();
            if (r.flag())
            {
                ActorCampaignMelee m;
                m.identity = r.str(512);
                m.state = r.meleeSnap();
                m.target = r.u64(); m.targetLife = r.u64(); m.contact = r.flag();
                g.primaryMelee = std::move(m);
            }
            if (r.flag()) g.primaryCast = r.cast();
            g.primaryCastResource = r.str(1024);
            g.primaryNpcAction = r.u64();
            g.primaryNpcTargetLife = r.u64();
            g.fleeTarget = r.u64();
            g.fleeUntil = r.u64();
            for (float& v : g.fleeDestination) v = r.f32();

            const uint64_t pwCount = r.u64();
            if (pwCount > ActorCampaignCombat::MaximumPowerUses || pwCount > r.remaining() / 24)
                throw std::invalid_argument("Sparse save powers invalid");
            g.powers.reserve(size_t(pwCount));
            for (uint64_t i = 0; i < pwCount; ++i)
                g.powers.push_back({ r.u64(), r.u64(), r.u64() });

            const uint64_t arrowCount = r.u64();
            if (arrowCount > MaximumActorProjectiles) throw std::invalid_argument("Sparse save arrows invalid");
            g.arrows.reserve(size_t(arrowCount));
            for (uint64_t i = 0; i < arrowCount; ++i)
            {
                BowProjectile a;
                a.caster = r.u64(); a.command = r.u64(); a.source = r.u64();
                a.ammunition = r.u64(); a.target = r.u64(); a.targetLife = r.u64();
                a.releaseTick = r.u64(); a.strength = r.f32();
                a.weapon = r.str(512); a.ammoRecord = r.str(512);
                for (float& v : a.position) v = r.f32();
                for (float& v : a.direction) v = r.f32();
                for (float& v : a.velocity) v = r.f32();
                a.condition = r.f32();
                a.steps = r.u64(); a.terminal = r.u64();
                a.casterKind = r.u64(); a.casterLife = r.u64(); a.targetKind = r.u64();
                if (r.flag()) a.cell = r.cellId();
                g.arrows.push_back(std::move(a));
            }

            const uint64_t projCount = r.u64();
            if (projCount > MaximumActorProjectiles) throw std::invalid_argument("Sparse save projectiles invalid");
            g.projectiles.reserve(size_t(projCount));
            for (uint64_t i = 0; i < projCount; ++i)
            {
                ActorCampaignProjectile p;
                p.caster = r.u64(); p.source = r.u64(); p.target = r.u64();
                p.generation = r.u64(); p.expiresTick = r.u64();
                p.sourceKind = r.u64(); p.effectSource = r.u64();
                for (float& v : p.position) v = r.f32();
                for (float& v : p.step) v = r.f32();
                p.targetKind = r.u64(); p.commandId = r.u64();
                p.casterKind = r.u64(); p.casterLife = r.u64();
                if (r.flag()) p.cell = r.cellId();
                g.projectiles.push_back(std::move(p));
            }

            const uint64_t dynCount = r.u64();
            if (dynCount > 256) throw std::invalid_argument("Sparse save dynamic actors invalid");
            g.dynamicActorStates.reserve(size_t(dynCount));
            for (uint64_t i = 0; i < dynCount; ++i)
            {
                SavedDynamicActorState d;
                d.actorId = r.u64();
                d.inventoryBytes = r.byteVec(MaxEquipmentBytes);
                d.stats = r.stats();
                d.life = r.life();
                d.actorSceneImage = r.byteVec(MaximumActorSceneImageBytes);
                d.knockedDown = r.flag();
                d.knockoutFrame = r.u32(1800);
                d.hitKnockdown = r.flag();
                d.hitRecoveryTicks = r.u32(1800);
                d.bodyAction = r.u64();
                d.hitGroup = r.u64();
                d.deathBody.action = r.u64();
                d.deathBody.group = r.u32(16);
                d.deathBody.frame = r.u32(1800);
                if (r.flag()) d.attack = r.neighborAttack();
                d.timedEffects = r.timedEffects();
                d.ai = r.actorAi();
                g.dynamicActorStates.push_back(std::move(d));
            }
            if (r.remaining() != 0) throw std::invalid_argument("Trailing bytes in sparse save global section");
            return g;
        }
    }

    bool isSparseWorldSave(std::span<const char> bytes) noexcept
    {
        if (bytes.size() < HeaderBytes) return false;
        uint64_t magic = 0;
        for (unsigned i = 0; i < 8; ++i)
            magic |= uint64_t(uint8_t(bytes[i])) << (8 * i);
        return magic == SparseWorldSaveMagic;
    }

    bool isSparseWorldSave(std::span<const std::byte> bytes) noexcept
    {
        return isSparseWorldSave({ reinterpret_cast<const char*>(bytes.data()), bytes.size() });
    }

    std::vector<char> encodeSavedCellState(const SavedCellState& cell)
    {
        std::vector<char> out;
        putCellId(out, cell.wireCell);
        putRefId(out, cell.engineCell);

        validateActorSpawns(cell.actorSpawns);
        putU64(out, cell.actorSpawns.size());
        for (const auto& sp : cell.actorSpawns)
        {
            putU64(out, sp.mPlacement);
            putU64(out, sp.mRecord);
        }

        if (cell.containers.size() > MaxEquipmentContainers)
            throw std::invalid_argument("Saved cell container count exceeds bound");
        putU64(out, cell.containers.size());
        for (const auto& c : cell.containers)
        {
            putU64(out, c.placementId);
            putRefId(out, c.baseRecord);
            putU64(out, c.lockLevel);
            putU64(out, c.lockRevision);
            putBytes(out, c.inventoryBytes);
        }

        putBytes(out, cell.worldItemsBytes);

        if (cell.doors.size() > 1024) throw std::invalid_argument("Saved cell door count exceeds bound");
        putU64(out, cell.doors.size());
        for (const auto& d : cell.doors)
        {
            putU64(out, d.placementId);
            putBytes(out, d.doorBytes);
        }

        if (cell.npcs.size() > MaximumCampaignActors)
            throw std::invalid_argument("Saved cell NPC count exceeds bound");
        putU64(out, cell.npcs.size());
        for (const auto& n : cell.npcs)
        {
            putU64(out, n.placementId);
            putRefId(out, n.baseRecord);
            putBytes(out, n.inventoryBytes);
            putStats(out, n.stats);
            putLife(out, n.life);
            putBytes(out, n.actorSceneImage);
            putU64(out, n.knockedDown ? 1 : 0);
            putU64(out, n.knockoutFrame);
            putU64(out, n.hitKnockdown ? 1 : 0);
            putU64(out, n.hitRecoveryTicks);
            putU64(out, n.bodyAction);
            putU64(out, n.hitGroup);
            putU64(out, n.deathBody.action);
            putU64(out, n.deathBody.group);
            putU64(out, n.deathBody.frame);
            putU64(out, n.cast.has_value() ? 1 : 0);
            if (n.cast) putCast(out, *n.cast);
            putU64(out, n.attack.has_value() ? 1 : 0);
            if (n.attack) putNeighborAttack(out, *n.attack);
            putTimedEffects(out, n.timedEffects);
            putCorprus(out, n.passiveCorprus);
            putPassiveApps(out, n.passiveApplications);
            putConditions(out, n.conditions);
            putActorAi(out, n.ai);
        }
        if (out.size() > MaximumSparseCellBytes)
            throw std::invalid_argument("Saved cell blob exceeds budget");
        return out;
    }

    SavedCellState decodeSavedCellState(std::span<const char> bytes)
    {
        if (bytes.empty() || bytes.size() > MaximumSparseCellBytes)
            throw std::invalid_argument("Saved cell blob size invalid");
        Reader r{ bytes };
        SavedCellState cell;
        cell.wireCell = r.cellId();
        cell.engineCell = r.refId();
        if (cell.engineCell.empty()) throw std::invalid_argument("Saved cell engine RefId empty");

        const uint64_t spawnCount = r.u64();
        if (spawnCount > MaximumCampaignActors || spawnCount > r.remaining() / 16)
            throw std::invalid_argument("Saved cell spawns invalid");
        cell.actorSpawns.reserve(size_t(spawnCount));
        for (uint64_t i = 0; i < spawnCount; ++i)
            cell.actorSpawns.push_back({ r.u64(), r.u64() });
        validateActorSpawns(cell.actorSpawns);

        const uint64_t contCount = r.u64();
        if (contCount > MaxEquipmentContainers) throw std::invalid_argument("Saved cell containers invalid");
        cell.containers.reserve(size_t(contCount));
        std::set<uint64_t> seenCont;
        for (uint64_t i = 0; i < contCount; ++i)
        {
            SavedContainerState c;
            c.placementId = r.u64();
            if (!c.placementId || !seenCont.insert(c.placementId).second)
                throw std::invalid_argument("Saved cell duplicate container placement");
            c.baseRecord = r.refId();
            const uint64_t lockLevel = r.u64();
            if (lockLevel > 1000) throw std::invalid_argument("Saved cell lock level invalid");
            c.lockLevel = uint16_t(lockLevel);
            c.lockRevision = r.u64();
            if (!c.lockRevision || c.lockRevision == UINT64_MAX)
                throw std::invalid_argument("Saved cell lock revision invalid");
            c.inventoryBytes = r.byteVec(MaxEquipmentBytes);
            cell.containers.push_back(std::move(c));
        }

        cell.worldItemsBytes = r.byteVec(MaxEquipmentBytes);

        const uint64_t doorCount = r.u64();
        if (doorCount > 1024) throw std::invalid_argument("Saved cell doors invalid");
        cell.doors.reserve(size_t(doorCount));
        std::set<uint64_t> seenDoors;
        for (uint64_t i = 0; i < doorCount; ++i)
        {
            SavedDoorState d;
            d.placementId = r.u64();
            if (!d.placementId || !seenDoors.insert(d.placementId).second)
                throw std::invalid_argument("Saved cell duplicate door placement");
            d.doorBytes = r.byteVec(MaxDoorBytes);
            cell.doors.push_back(std::move(d));
        }

        const uint64_t npcCount = r.u64();
        if (npcCount > MaximumCampaignActors) throw std::invalid_argument("Saved cell NPCs invalid");
        cell.npcs.reserve(size_t(npcCount));
        std::set<uint64_t> seenNpcs;
        for (uint64_t i = 0; i < npcCount; ++i)
        {
            SavedNpcState n;
            n.placementId = r.u64();
            if (!n.placementId || !seenNpcs.insert(n.placementId).second)
                throw std::invalid_argument("Saved cell duplicate NPC placement");
            n.baseRecord = r.refId();
            n.inventoryBytes = r.byteVec(MaxEquipmentBytes);
            n.stats = r.stats();
            n.life = r.life();
            n.actorSceneImage = r.byteVec(MaximumActorSceneImageBytes);
            n.knockedDown = r.flag();
            n.knockoutFrame = r.u32(1800);
            n.hitKnockdown = r.flag();
            n.hitRecoveryTicks = r.u32(1800);
            n.bodyAction = r.u64();
            n.hitGroup = r.u64();
            n.deathBody.action = r.u64();
            n.deathBody.group = r.u32(16);
            n.deathBody.frame = r.u32(1800);
            if (r.flag()) n.cast = r.cast();
            if (r.flag()) n.attack = r.neighborAttack();
            n.timedEffects = r.timedEffects();
            n.passiveCorprus = r.corprus();
            n.passiveApplications = r.passiveApps();
            n.conditions = r.conditions();
            n.ai = r.actorAi();
            cell.npcs.push_back(std::move(n));
        }

        if (r.remaining() != 0) throw std::invalid_argument("Trailing bytes in saved cell blob");
        return cell;
    }

    std::vector<char> encodePersonalStoriesSection(std::span<const SavedPersonalStory> stories)
    {
        if (stories.size() > 16384) throw std::invalid_argument("Sparse save story count exceeds bound");
        std::vector<char> out;
        putU64(out, stories.size());
        for (const auto& s : stories)
        {
            putU64(out, s.character);
            putU64(out, s.story);
            putU64(out, s.sourceCell.has_value() ? 1 : 0);
            if (s.sourceCell) putCellId(out, *s.sourceCell);
            if (s.speakerBases.size() > 256)
                throw std::invalid_argument("Sparse save story speaker bases exceed bound");
            putU64(out, s.speakerBases.size());
            for (const auto& base : s.speakerBases) putRefId(out, base);
            putBytes(out, s.instanceBytes);
        }
        return out;
    }

    std::vector<SavedPersonalStory> decodePersonalStoriesSection(std::span<const char> bytes)
    {
        if (bytes.empty()) return {};
        Reader r{ bytes };
        const uint64_t count = r.u64();
        if (count > 16384) throw std::invalid_argument("Sparse save story count invalid");
        std::vector<SavedPersonalStory> out;
        out.reserve(size_t(count));
        std::set<std::pair<uint64_t, uint64_t>> seen;
        for (uint64_t i = 0; i < count; ++i)
        {
            SavedPersonalStory s;
            s.character = r.u64();
            s.story = r.u64();
            if (!s.character || !s.story || !seen.emplace(s.character, s.story).second)
                throw std::invalid_argument("Sparse save duplicate or zero personal story key");
            if (r.flag()) s.sourceCell = r.cellId();
            const uint64_t spCount = r.u64();
            if (spCount > 256) throw std::invalid_argument("Sparse save story speaker count invalid");
            s.speakerBases.reserve(size_t(spCount));
            for (uint64_t k = 0; k < spCount; ++k) s.speakerBases.push_back(r.refId());
            s.instanceBytes = r.byteVec(MaximumPersonalScriptImageBytes);
            out.push_back(std::move(s));
        }
        if (r.remaining() != 0) throw std::invalid_argument("Trailing bytes in sparse save stories section");
        return out;
    }

    std::vector<char> encodeSparseWorldSave(const SparseWorldSave& save)
    {
        std::vector<char> s0;
        putPlayerPhysicsStates(s0, save.playerFrames);
        const auto s1 = encodePlayersSection(save.players);
        const auto s2 = encodeGlobalSection(save.global);
        const auto& s3 = save.dynamicActorsBytes;
        const auto& s4 = save.sharedScriptBytes;
        const auto& s5 = save.luaRuntimeBytes;
        const auto s6 = encodePersonalStoriesSection(save.personalStories);

        if (save.cellBlobs.size() > MaximumSparseSavedCells)
            throw std::invalid_argument("Sparse save cell count exceeds bound");
        std::vector<char> s7;
        putU64(s7, save.cellBlobs.size());
        for (const auto& [cellId, blob] : save.cellBlobs)
        {
            if (blob.empty() || blob.size() > MaximumSparseCellBytes)
                throw std::invalid_argument("Sparse save cell blob empty or oversized");
            putCellId(s7, cellId);
            putBytes(s7, blob);
        }

        const std::array<std::span<const char>, SectionCount> sections{ s0, s1, s2, s3, s4, s5, s6, s7 };
        size_t total = HeaderBytes;
        for (const auto& sec : sections)
        {
            if (sec.size() > MaximumSparseSaveBytes - total)
                throw std::invalid_argument("Sparse save total size exceeds budget");
            total += sec.size();
        }
        std::vector<char> out;
        out.reserve(total);
        putU64(out, SparseWorldSaveMagic);
        putU64(out, SparseWorldSaveVersion);
        for (unsigned char b : save.contentPolicyHash) out.push_back(static_cast<char>(b));
        for (const auto& sec : sections) putU64(out, sec.size());
        for (const auto& sec : sections) out.insert(out.end(), sec.begin(), sec.end());
        return out;
    }

    SparseWorldSave decodeSparseWorldSave(std::span<const char> bytes,
        std::optional<std::array<unsigned char, 32>> expectedHash)
    {
        if (bytes.size() < HeaderBytes || bytes.size() > MaximumSparseSaveBytes)
            throw std::invalid_argument("Sparse save size invalid");
        Reader r{ bytes };
        if (r.u64() != SparseWorldSaveMagic)
            throw std::invalid_argument("Sparse save magic invalid");
        if (r.u64() != SparseWorldSaveVersion)
            throw std::invalid_argument("Sparse save format version incompatible");
        SparseWorldSave save;
        const auto hashSpan = r.take(32);
        for (size_t i = 0; i < 32; ++i)
            save.contentPolicyHash[i] = static_cast<unsigned char>(hashSpan[i]);
        if (expectedHash && save.contentPolicyHash != *expectedHash)
            throw std::invalid_argument("Sparse save content/policy/runtime version mismatch");

        std::array<size_t, SectionCount> lengths{};
        size_t sum = 0;
        for (size_t i = 0; i < SectionCount; ++i)
        {
            const uint64_t len = r.u64();
            if (len > r.remaining() - sum)
                throw std::invalid_argument("Sparse save section lengths exceed file size");
            lengths[i] = size_t(len);
            sum += size_t(len);
        }
        if (sum != r.remaining())
            throw std::invalid_argument("Sparse save trailing or missing section bytes");

        std::array<std::span<const char>, SectionCount> sections{};
        for (size_t i = 0; i < SectionCount; ++i)
            sections[i] = r.take(lengths[i]);

        {
            size_t physOff = 0;
            save.playerFrames = getPlayerPhysicsStates(sections[0], physOff);
            if (physOff != sections[0].size())
                throw std::invalid_argument("Sparse save trailing bytes in player physics section");
        }
        save.players = decodePlayersSection(sections[1]);
        save.global = decodeGlobalSection(sections[2]);
        save.dynamicActorsBytes.assign(sections[3].begin(), sections[3].end());
        save.sharedScriptBytes.assign(sections[4].begin(), sections[4].end());
        save.luaRuntimeBytes.assign(sections[5].begin(), sections[5].end());
        save.personalStories = decodePersonalStoriesSection(sections[6]);

        Reader cr{ sections[7] };
        const uint64_t cellCount = cr.u64();
        if (cellCount > MaximumSparseSavedCells)
            throw std::invalid_argument("Sparse save cell count exceeds bound");
        for (uint64_t i = 0; i < cellCount; ++i)
        {
            const auto cid = cr.cellId();
            auto blob = cr.byteVec(MaximumSparseCellBytes);
            // Structural preflight decode of every cell blob before installation.
            const auto decodedCell = decodeSavedCellState(blob);
            if (decodedCell.wireCell != cid)
                throw std::invalid_argument("Sparse save cell blob key mismatch");
            if (!save.cellBlobs.emplace(cid, std::move(blob)).second)
                throw std::invalid_argument("Sparse save duplicate cell entry");
        }
        if (cr.remaining() != 0)
            throw std::invalid_argument("Sparse save trailing bytes in cells section");
        return save;
    }

    namespace
    {
        std::vector<char> spliceSparseSection(std::span<const char> bytes, size_t sectionIdx,
            std::span<const char> replacement)
        {
            if (bytes.size() < HeaderBytes || bytes.size() > MaximumSparseSaveBytes || sectionIdx >= SectionCount)
                throw std::invalid_argument("Sparse save splice target invalid");
            Reader r{ bytes };
            if (r.u64() != SparseWorldSaveMagic || r.u64() != SparseWorldSaveVersion)
                throw std::invalid_argument("Sparse save splice header invalid");
            r.take(32);
            std::array<size_t, SectionCount> lengths{};
            size_t total = 0;
            for (size_t i = 0; i < SectionCount; ++i)
            {
                const uint64_t len = r.u64();
                if (len > bytes.size() - HeaderBytes - total)
                    throw std::invalid_argument("Sparse save splice lengths invalid");
                lengths[i] = size_t(len);
                total += size_t(len);
            }
            if (total != bytes.size() - HeaderBytes)
                throw std::invalid_argument("Sparse save splice size mismatch");
            const size_t newTotal = bytes.size() - lengths[sectionIdx] + replacement.size();
            if (newTotal > MaximumSparseSaveBytes)
                throw std::invalid_argument("Sparse save splice exceeds budget");
            size_t secOffset = HeaderBytes;
            for (size_t i = 0; i < sectionIdx; ++i) secOffset += lengths[i];
            std::vector<char> out;
            out.reserve(newTotal);
            out.insert(out.end(), bytes.begin(), bytes.begin() + 48 + sectionIdx * 8);
            putU64(out, replacement.size());
            out.insert(out.end(), bytes.begin() + 48 + (sectionIdx + 1) * 8, bytes.begin() + secOffset);
            out.insert(out.end(), replacement.begin(), replacement.end());
            out.insert(out.end(), bytes.begin() + secOffset + lengths[sectionIdx], bytes.end());
            return out;
        }
    }

    std::vector<char> replaceSparseWorldPlayerPhysics(std::span<const char> bytes,
        std::span<const PlayerPhysicsState> states)
    {
        std::vector<char> encoded;
        putPlayerPhysicsStates(encoded, states);
        return spliceSparseSection(bytes, 0, encoded);
    }

    std::vector<char> replaceSparseWorldPersonalStories(std::span<const char> bytes,
        std::span<const SavedPersonalStory> stories)
    {
        const auto encoded = encodePersonalStoriesSection(stories);
        return spliceSparseSection(bytes, 6, encoded);
    }
}
