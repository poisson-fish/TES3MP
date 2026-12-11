#include <tes3mp/compact_wire.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <stdexcept>

namespace TES3MP
{
    namespace
    {
        constexpr std::uint64_t PlacedRefBit = std::uint64_t{ 1 } << 63;
        constexpr std::uint64_t DynamicRefMask = std::uint64_t{ 3 } << 62;
        constexpr std::uint64_t DynamicRefBits = std::uint64_t{ 3 } << 62;

        bool validText(std::string_view value, std::size_t maxLen, bool allowEmpty = true) noexcept
        {
            return (allowEmpty || !value.empty()) && value.size() <= maxLen
                && value.find('\0') == std::string_view::npos;
        }

        bool validFiniteFloat(float value, float absMax = 1e7f) noexcept
        {
            return std::isfinite(value) && std::abs(value) <= absMax;
        }

        std::uint64_t zigzagEncode(std::int64_t value) noexcept
        {
            return (static_cast<std::uint64_t>(value) << 1)
                ^ static_cast<std::uint64_t>(value >> 63);
        }

        std::int64_t zigzagDecode(std::uint64_t value) noexcept
        {
            return static_cast<std::int64_t>((value >> 1) ^ (~(value & 1) + 1));
        }

        std::uint16_t quantizeYawRadians(float radians) noexcept
        {
            constexpr double TwoPi = 2.0 * std::numbers::pi_v<double>;
            double wrapped = std::fmod(static_cast<double>(radians), TwoPi);
            if (wrapped < 0.0)
                wrapped += TwoPi;
            const auto scaled = static_cast<long long>(std::llround((wrapped / TwoPi) * 65536.0)) & 0xffff;
            return static_cast<std::uint16_t>(scaled);
        }

        float dequantizeYawRadians(std::uint16_t encoded) noexcept
        {
            constexpr double TwoPi = 2.0 * std::numbers::pi_v<double>;
            return static_cast<float>((static_cast<double>(encoded) / 65536.0) * TwoPi);
        }

        std::uint16_t quantizeUnitFloat(float value) noexcept
        {
            const float clamped = std::clamp(value, 0.f, 1.f);
            return static_cast<std::uint16_t>(std::lround(clamped * 65535.f));
        }

        float dequantizeUnitFloat(std::uint16_t encoded) noexcept
        {
            return static_cast<float>(encoded) / 65535.f;
        }

        struct Writer
        {
            std::vector<std::byte> bytes;

            void u8(std::uint8_t value) { bytes.push_back(static_cast<std::byte>(value)); }

            void u16(std::uint16_t value)
            {
                u8(static_cast<std::uint8_t>(value & 0xffu));
                u8(static_cast<std::uint8_t>((value >> 8) & 0xffu));
            }

            void i16(std::int16_t value) { u16(static_cast<std::uint16_t>(value)); }

            void u32(std::uint32_t value)
            {
                for (unsigned i = 0; i < 4; ++i)
                    u8(static_cast<std::uint8_t>((value >> (8u * i)) & 0xffu));
            }

            void i32(std::int32_t value) { u32(static_cast<std::uint32_t>(value)); }

            void u64(std::uint64_t value)
            {
                for (unsigned i = 0; i < 8; ++i)
                    u8(static_cast<std::uint8_t>((value >> (8u * i)) & 0xffu));
            }

            void i64(std::int64_t value) { u64(static_cast<std::uint64_t>(value)); }

            void f32(float value) { u32(std::bit_cast<std::uint32_t>(value)); }

            void varu(std::uint64_t value)
            {
                while (value >= 0x80u)
                {
                    u8(static_cast<std::uint8_t>((value & 0x7fu) | 0x80u));
                    value >>= 7u;
                }
                u8(static_cast<std::uint8_t>(value));
            }

            void vars(std::int64_t value) { varu(zigzagEncode(value)); }

            void raw(std::span<const std::byte> data) { bytes.insert(bytes.end(), data.begin(), data.end()); }

            void string(std::string_view text)
            {
                varu(text.size());
                for (unsigned char ch : text)
                    u8(ch);
            }

            // Compact encoding for Morrowind/TR placed ref IDs (PlacedRefTag | plugin<<32 | refIdx).
            // Encodes Morrowind.esm refs in 3-4 bytes instead of 8 bytes, losslessly.
            void compactRefId(std::uint64_t id)
            {
                if ((id & DynamicRefMask) == DynamicRefBits)
                {
                    const std::uint64_t payload = id & ~DynamicRefMask;
                    u8(0x03u);
                    varu(payload);
                    return;
                }
                if ((id & PlacedRefBit) != 0)
                {
                    const std::uint32_t plugin = static_cast<std::uint32_t>((id & ~PlacedRefBit) >> 32u);
                    const std::uint32_t refIdx = static_cast<std::uint32_t>(id & 0xffffffffu);
                    if (plugin == 0)
                    {
                        u8(0x01u);
                        varu(refIdx);
                    }
                    else
                    {
                        u8(0x02u);
                        varu(plugin);
                        varu(refIdx);
                    }
                    return;
                }
                u8(0x00u);
                varu(id);
            }

            void cell(const CellId& value)
            {
                if (const auto* interior = value.asInterior())
                {
                    u8(1);
                    u64(interior->cellSpace().value());
                }
                else
                {
                    const auto& ext = *value.asExterior();
                    u8(2);
                    varu(ext.worldspace().value());
                    vars(ext.gridX());
                    vars(ext.gridY());
                }
            }

            void door(const NativeDoorSnapshot& value)
            {
                compactRefId(value.placement);
                varu(value.motion);
                f32(value.angle);
                f32(value.stepSeconds);
                const std::uint8_t flags = static_cast<std::uint8_t>((value.direction & 0x03u)
                    | (value.blocked ? 0x04u : 0x00u) | (value.lockLevel != 0 ? 0x08u : 0x00u)
                    | (value.contactRevision != 1 ? 0x10u : 0x00u));
                u8(flags);
                if (value.lockLevel != 0)
                    varu(value.lockLevel);
                if (value.contactRevision != 1)
                    varu(value.contactRevision);
            }

            void itemStack(const CanonicalItemStack& stack)
            {
                compactRefId(stack.stackId.value());
                varu(stack.prototypeId.value());
                const std::uint8_t flags = static_cast<std::uint8_t>((stack.count != 1 ? 0x01u : 0x00u)
                    | (stack.condition != 0xffffffffu ? 0x02u : 0x00u)
                    | (stack.enchantmentCharge != 0 ? 0x04u : 0x00u)
                    | (stack.soulPrototype.has_value() ? 0x08u : 0x00u));
                u8(flags);
                if (stack.count != 1)
                    varu(stack.count);
                if (stack.condition != 0xffffffffu)
                    varu(stack.condition);
                if (stack.enchantmentCharge != 0)
                    varu(stack.enchantmentCharge);
                if (stack.soulPrototype)
                    varu(stack.soulPrototype->value());
            }

            void position3(const Position3& pos)
            {
                vars(pos.x());
                vars(pos.y());
                vars(pos.z());
            }

            void sparseEquipmentSlots(
                const std::array<std::optional<ItemPrototypeId>, static_cast<std::size_t>(EquipmentSlot::Count)>& slots)
            {
                std::uint32_t mask = 0;
                for (std::size_t i = 0; i < slots.size(); ++i)
                    if (slots[i].has_value())
                        mask |= (std::uint32_t{ 1 } << i);
                varu(mask);
                for (std::size_t i = 0; i < slots.size(); ++i)
                    if (slots[i].has_value())
                        varu(slots[i]->value());
            }
        };

        struct Reader
        {
            std::span<const std::byte> bytes;

            explicit Reader(std::span<const std::byte> input) : bytes(input) {}

            bool empty() const noexcept { return bytes.empty(); }

            std::uint8_t u8()
            {
                if (bytes.empty())
                    throw std::invalid_argument("compact wire truncated u8");
                const auto v = std::to_integer<std::uint8_t>(bytes[0]);
                bytes = bytes.subspan(1);
                return v;
            }

            std::uint16_t u16()
            {
                if (bytes.size() < 2)
                    throw std::invalid_argument("compact wire truncated u16");
                const std::uint16_t v = static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(bytes[0]))
                    | (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(bytes[1])) << 8u);
                bytes = bytes.subspan(2);
                return v;
            }

            std::int16_t i16() { return static_cast<std::int16_t>(u16()); }

            std::uint32_t u32()
            {
                if (bytes.size() < 4)
                    throw std::invalid_argument("compact wire truncated u32");
                std::uint32_t v = 0;
                for (unsigned i = 0; i < 4; ++i)
                    v |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[i])) << (8u * i);
                bytes = bytes.subspan(4);
                return v;
            }

            std::int32_t i32() { return static_cast<std::int32_t>(u32()); }

            std::uint64_t u64()
            {
                if (bytes.size() < 8)
                    throw std::invalid_argument("compact wire truncated u64");
                std::uint64_t v = 0;
                for (unsigned i = 0; i < 8; ++i)
                    v |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes[i])) << (8u * i);
                bytes = bytes.subspan(8);
                return v;
            }

            std::int64_t i64() { return static_cast<std::int64_t>(u64()); }

            float f32() { return std::bit_cast<float>(u32()); }

            std::uint64_t varu()
            {
                std::uint64_t result = 0;
                unsigned shift = 0;
                for (unsigned i = 0; i < 10; ++i)
                {
                    const auto b = u8();
                    if (i == 9 && b > 1)
                        throw std::invalid_argument("compact wire varint overflow");
                    result |= static_cast<std::uint64_t>(b & 0x7fu) << shift;
                    if ((b & 0x80u) == 0)
                        return result;
                    shift += 7u;
                }
                throw std::invalid_argument("compact wire varint unterminated");
            }

            std::int64_t vars() { return zigzagDecode(varu()); }

            std::size_t count(std::size_t limit)
            {
                const auto v = varu();
                if (v > limit)
                    throw std::invalid_argument("compact wire count exceeded");
                return static_cast<std::size_t>(v);
            }

            std::string string(std::size_t maxLen, bool allowEmpty = true)
            {
                const auto n = count(maxLen);
                if (n > bytes.size())
                    throw std::invalid_argument("compact wire string truncated");
                std::string value(reinterpret_cast<const char*>(bytes.data()), n);
                bytes = bytes.subspan(n);
                if (!validText(value, maxLen, allowEmpty))
                    throw std::invalid_argument("compact wire invalid text");
                return value;
            }

            std::uint64_t compactRefId()
            {
                const auto tag = u8();
                switch (tag)
                {
                    case 0x00u:
                        return varu();
                    case 0x01u:
                    {
                        const auto refIdx = varu();
                        if (refIdx > 0xffffffffull)
                            throw std::invalid_argument("compact wire placed ref index overflow");
                        return PlacedRefBit | refIdx;
                    }
                    case 0x02u:
                    {
                        const auto plugin = varu();
                        const auto refIdx = varu();
                        if (plugin == 0 || plugin > 0x7fffffffull || refIdx > 0xffffffffull)
                            throw std::invalid_argument("compact wire placed ref plugin/index overflow");
                        return PlacedRefBit | (plugin << 32u) | refIdx;
                    }
                    case 0x03u:
                    {
                        const auto payload = varu();
                        if ((payload & DynamicRefMask) != 0)
                            throw std::invalid_argument("compact wire dynamic ref overflow");
                        return DynamicRefBits | payload;
                    }
                    default:
                        throw std::invalid_argument("compact wire unknown ref tag");
                }
            }

            template <class T>
            T strongVaru()
            {
                const auto v = T::fromValue(varu());
                if (!v)
                    throw std::invalid_argument("compact wire invalid strong value");
                return *v;
            }

            template <class T>
            T strongRef()
            {
                const auto v = T::fromValue(compactRefId());
                if (!v)
                    throw std::invalid_argument("compact wire invalid strong ref");
                return *v;
            }

            CellId cell()
            {
                const auto kind = u8();
                if (kind == 1)
                {
                    const auto space = CellSpaceId::fromValue(u64());
                    if (!space)
                        throw std::invalid_argument("compact wire invalid interior space");
                    return CellId::interior(*space);
                }
                if (kind == 2)
                {
                    const auto space = strongVaru<CellSpaceId>();
                    const auto gx = vars();
                    const auto gy = vars();
                    if (gx < std::numeric_limits<std::int32_t>::min() || gx > std::numeric_limits<std::int32_t>::max()
                        || gy < std::numeric_limits<std::int32_t>::min()
                        || gy > std::numeric_limits<std::int32_t>::max())
                        throw std::invalid_argument("compact wire exterior grid overflow");
                    return CellId::exterior(space, static_cast<std::int32_t>(gx), static_cast<std::int32_t>(gy));
                }
                throw std::invalid_argument("compact wire invalid cell kind");
            }

            NativeDoorSnapshot door()
            {
                NativeDoorSnapshot out;
                out.placement = compactRefId();
                out.motion = varu();
                out.angle = f32();
                out.stepSeconds = f32();
                const auto flags = u8();
                if ((flags & ~0x1fu) != 0)
                    throw std::invalid_argument("compact wire invalid door flags");
                out.direction = flags & 0x03u;
                out.blocked = (flags & 0x04u) != 0;
                if ((flags & 0x08u) != 0)
                {
                    const auto lvl = varu();
                    if (lvl > 1000)
                        throw std::invalid_argument("compact wire invalid lock level");
                    out.lockLevel = static_cast<std::uint16_t>(lvl);
                }
                if ((flags & 0x10u) != 0)
                    out.contactRevision = varu();
                if (!(out.placement >> 63u) || !out.motion || !std::isfinite(out.angle)
                    || !std::isfinite(out.stepSeconds) || out.stepSeconds <= 0.f || out.stepSeconds > 1.f
                    || out.direction > 2 || (!out.direction && out.blocked) || !out.contactRevision)
                    throw std::invalid_argument("compact wire invalid door snapshot");
                return out;
            }

            CanonicalItemStack itemStack()
            {
                const auto stackId = strongRef<ItemStackId>();
                const auto protoId = strongVaru<ItemPrototypeId>();
                const auto flags = u8();
                if ((flags & ~0x0fu) != 0)
                    throw std::invalid_argument("compact wire invalid stack flags");
                std::uint32_t cnt = 1;
                if ((flags & 0x01u) != 0)
                {
                    const auto v = varu();
                    if (v == 0 || v > std::numeric_limits<std::uint32_t>::max())
                        throw std::invalid_argument("compact wire invalid stack count");
                    cnt = static_cast<std::uint32_t>(v);
                }
                std::uint32_t cond = 0xffffffffu;
                if ((flags & 0x02u) != 0)
                {
                    const auto v = varu();
                    if (v > std::numeric_limits<std::uint32_t>::max())
                        throw std::invalid_argument("compact wire invalid stack condition");
                    cond = static_cast<std::uint32_t>(v);
                }
                std::uint32_t charge = 0;
                if ((flags & 0x04u) != 0)
                {
                    const auto v = varu();
                    if (v > std::numeric_limits<std::uint32_t>::max())
                        throw std::invalid_argument("compact wire invalid stack charge");
                    charge = static_cast<std::uint32_t>(v);
                }
                std::optional<ActorPrototypeId> soul;
                if ((flags & 0x08u) != 0)
                    soul = strongVaru<ActorPrototypeId>();
                return CanonicalItemStack{ stackId, protoId, cnt, cond, charge, soul };
            }

            Position3 position3()
            {
                const auto x = vars();
                const auto y = vars();
                const auto z = vars();
                return Position3(x, y, z);
            }

            std::array<std::optional<ItemPrototypeId>, static_cast<std::size_t>(EquipmentSlot::Count)>
            sparseEquipmentSlots()
            {
                std::array<std::optional<ItemPrototypeId>, static_cast<std::size_t>(EquipmentSlot::Count)> slots{};
                const auto mask = varu();
                constexpr std::uint64_t AllSlotsMask = (std::uint64_t{ 1 } << slots.size()) - 1u;
                if ((mask & ~AllSlotsMask) != 0)
                    throw std::invalid_argument("compact wire invalid equipment slot mask");
                for (std::size_t i = 0; i < slots.size(); ++i)
                    if ((mask & (std::uint64_t{ 1 } << i)) != 0)
                        slots[i] = strongVaru<ItemPrototypeId>();
                return slots;
            }
        };

        void writePlayerSpatial(Writer& w, const CompactPlayerSpatialDelta& value)
        {
            w.varu(value.playerId.value());
            const auto pos = value.position;
            const auto vel = value.linearVelocity;
            const bool hasVelocity = vel != LinearVelocity3(0, 0, 0);
            const bool wideCoords = pos.x() < std::numeric_limits<std::int32_t>::min()
                || pos.x() > std::numeric_limits<std::int32_t>::max()
                || pos.y() < std::numeric_limits<std::int32_t>::min()
                || pos.y() > std::numeric_limits<std::int32_t>::max()
                || pos.z() < std::numeric_limits<std::int32_t>::min()
                || pos.z() > std::numeric_limits<std::int32_t>::max();
            const bool narrowVelocity = !value.exactLocal && hasVelocity
                && vel.x() >= -32768 * 16 && vel.x() <= 32767 * 16
                && vel.y() >= -32768 * 16 && vel.y() <= 32767 * 16
                && vel.z() >= -32768 * 16 && vel.z() <= 32767 * 16;
            const bool fullVelocity = hasVelocity && !narrowVelocity;
            const bool hasMeta = value.entityId.has_value() || value.appearanceId.has_value()
                || value.entityRevision.has_value() || value.authorityEpoch.has_value();

            std::uint8_t flags = static_cast<std::uint8_t>(static_cast<std::uint8_t>(value.locomotionMode) & 0x03u);
            if (hasVelocity)
                flags |= 0x04u;
            if (value.cell.has_value())
                flags |= 0x08u;
            if (value.exactLocal)
                flags |= 0x10u;
            if (wideCoords)
                flags |= 0x20u;
            if (hasMeta)
                flags |= 0x40u;
            if (fullVelocity)
                flags |= 0x80u;
            w.u8(flags);

            if (hasMeta)
            {
                const std::uint8_t metaMask = static_cast<std::uint8_t>((value.entityId ? 0x01u : 0u)
                    | (value.appearanceId ? 0x02u : 0u) | (value.entityRevision ? 0x04u : 0u)
                    | (value.authorityEpoch ? 0x08u : 0u));
                w.u8(metaMask);
                if (value.entityId)
                    w.varu(value.entityId->value());
                if (value.appearanceId)
                    w.varu(value.appearanceId->value());
                if (value.entityRevision)
                    w.varu(value.entityRevision->value());
                if (value.authorityEpoch)
                    w.varu(value.authorityEpoch->value());
            }
            if (value.cell)
                w.cell(*value.cell);
            if (wideCoords)
            {
                w.i64(pos.x());
                w.i64(pos.y());
                w.i64(pos.z());
            }
            else
            {
                w.i32(static_cast<std::int32_t>(pos.x()));
                w.i32(static_cast<std::int32_t>(pos.y()));
                w.i32(static_cast<std::int32_t>(pos.z()));
            }
            if (value.exactLocal)
            {
                w.u32(value.orientation.x().value());
                w.u32(value.orientation.y().value());
                w.u32(value.orientation.z().value());
            }
            else
            {
                // Quantize pitch (x) and yaw (z) to 16 bits (0.0055 deg resolution).
                w.u16(static_cast<std::uint16_t>(value.orientation.x().value() >> 16u));
                w.u16(static_cast<std::uint16_t>(value.orientation.z().value() >> 16u));
            }
            if (hasVelocity)
            {
                if (fullVelocity)
                {
                    w.vars(vel.x());
                    w.vars(vel.y());
                    w.vars(vel.z());
                }
                else
                {
                    w.i16(static_cast<std::int16_t>(vel.x() / 16));
                    w.i16(static_cast<std::int16_t>(vel.y() / 16));
                    w.i16(static_cast<std::int16_t>(vel.z() / 16));
                }
            }
        }

        CompactPlayerSpatialDelta readPlayerSpatial(Reader& r)
        {
            CompactPlayerSpatialDelta out;
            out.playerId = r.strongVaru<PlayerId>();
            const auto flags = r.u8();
            out.locomotionMode = static_cast<LocomotionMode>(flags & 0x03u);
            const bool hasVelocity = (flags & 0x04u) != 0;
            const bool hasCell = (flags & 0x08u) != 0;
            out.exactLocal = (flags & 0x10u) != 0;
            const bool wideCoords = (flags & 0x20u) != 0;
            const bool hasMeta = (flags & 0x40u) != 0;
            const bool fullVelocity = (flags & 0x80u) != 0;
            if (!hasVelocity && fullVelocity)
                throw std::invalid_argument("compact wire velocity flag mismatch");

            if (hasMeta)
            {
                const auto metaMask = r.u8();
                if ((metaMask & ~0x0fu) != 0)
                    throw std::invalid_argument("compact wire invalid meta mask");
                if ((metaMask & 0x01u) != 0)
                    out.entityId = r.strongVaru<EntityId>();
                if ((metaMask & 0x02u) != 0)
                    out.appearanceId = r.strongVaru<AppearanceId>();
                if ((metaMask & 0x04u) != 0)
                    out.entityRevision = r.strongVaru<EntityRevision>();
                if ((metaMask & 0x08u) != 0)
                    out.authorityEpoch = r.strongVaru<AuthorityEpoch>();
            }
            if (hasCell)
                out.cell = r.cell();
            if (wideCoords)
            {
                const auto x = r.i64();
                const auto y = r.i64();
                const auto z = r.i64();
                out.position = Position3(x, y, z);
            }
            else
            {
                const auto x = r.i32();
                const auto y = r.i32();
                const auto z = r.i32();
                out.position = Position3(x, y, z);
            }
            if (out.exactLocal)
            {
                const auto rx = r.u32();
                const auto ry = r.u32();
                const auto rz = r.u32();
                out.orientation = Orientation3(Turn32::fromValue(rx), Turn32::fromValue(ry), Turn32::fromValue(rz));
            }
            else
            {
                const auto rx = static_cast<std::uint32_t>(r.u16()) << 16u;
                const auto rz = static_cast<std::uint32_t>(r.u16()) << 16u;
                out.orientation = Orientation3(Turn32::fromValue(rx), Turn32::fromValue(0), Turn32::fromValue(rz));
            }
            if (hasVelocity)
            {
                if (fullVelocity)
                {
                    const auto vx = r.vars();
                    const auto vy = r.vars();
                    const auto vz = r.vars();
                    out.linearVelocity = LinearVelocity3(vx, vy, vz);
                }
                else
                {
                    const auto vx = static_cast<std::int64_t>(r.i16()) * 16;
                    const auto vy = static_cast<std::int64_t>(r.i16()) * 16;
                    const auto vz = static_cast<std::int64_t>(r.i16()) * 16;
                    out.linearVelocity = LinearVelocity3(vx, vy, vz);
                }
            }
            return out;
        }

        void writeNpcMotion(Writer& w, const CompactNpcMotionDelta& value, ServerTick baseTick)
        {
            const bool hasVelocity = value.velocity[0] != 0.f || value.velocity[1] != 0.f || value.velocity[2] != 0.f;
            const bool tickDiffers = value.tick != baseTick.value();
            const bool wideVelocity = hasVelocity
                && (std::abs(value.velocity[0]) > 4096.f || std::abs(value.velocity[1]) > 4096.f
                    || std::abs(value.velocity[2]) > 4096.f);
            const bool hasLocomotion = value.locomotion != LocomotionMode::Walk;
            const bool hasIdleAnim = value.idleAnim != 0;
            const bool hasHeadTrack = value.headTracking;
            std::uint8_t flags = 0;
            if (hasVelocity)
                flags |= 0x01u;
            if (wideVelocity)
                flags |= 0x02u;
            if (tickDiffers)
                flags |= 0x04u;
            if (hasLocomotion)
                flags |= 0x08u;
            if (hasIdleAnim)
                flags |= 0x10u;
            if (hasHeadTrack)
                flags |= 0x20u;
            w.u8(flags);
            w.compactRefId(value.placement);
            if (tickDiffers)
                w.varu(value.tick);
            w.f32(value.position[0]);
            w.f32(value.position[1]);
            w.f32(value.position[2]);
            w.u16(quantizeYawRadians(value.yaw));
            if (hasVelocity)
            {
                if (wideVelocity)
                {
                    w.f32(value.velocity[0]);
                    w.f32(value.velocity[1]);
                    w.f32(value.velocity[2]);
                }
                else
                {
                    for (std::size_t axis = 0; axis < 3; ++axis)
                    {
                        const auto q = std::clamp(
                            static_cast<long>(std::lround(value.velocity[axis] * 4.f)), -32768l, 32767l);
                        w.i16(static_cast<std::int16_t>(q));
                    }
                }
            }
            if (hasLocomotion)
                w.u8(static_cast<std::uint8_t>(value.locomotion));
            if (hasIdleAnim)
                w.u8(value.idleAnim);
            if (hasHeadTrack)
            {
                w.u16(quantizeYawRadians(value.headYaw));
                w.u16(quantizeYawRadians(value.headPitch));
            }
        }

        CompactNpcMotionDelta readNpcMotion(Reader& r, ServerTick baseTick)
        {
            CompactNpcMotionDelta out;
            const auto flags = r.u8();
            if ((flags & ~0x3fu) != 0)
                throw std::invalid_argument("compact wire invalid npc motion flags");
            const bool hasVelocity = (flags & 0x01u) != 0;
            const bool wideVelocity = (flags & 0x02u) != 0;
            const bool tickDiffers = (flags & 0x04u) != 0;
            const bool hasLocomotion = (flags & 0x08u) != 0;
            const bool hasIdleAnim = (flags & 0x10u) != 0;
            const bool hasHeadTrack = (flags & 0x20u) != 0;
            if (!hasVelocity && wideVelocity)
                throw std::invalid_argument("compact wire npc velocity flag mismatch");
            out.placement = r.compactRefId();
            if (!(out.placement >> 63u))
                throw std::invalid_argument("compact wire npc placement missing tag");
            out.tick = tickDiffers ? r.varu() : baseTick.value();
            if (out.tick == 0 || out.tick > baseTick.value())
                throw std::invalid_argument("compact wire invalid npc motion tick");
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                out.position[axis] = r.f32();
                if (!validFiniteFloat(out.position[axis], 1e7f))
                    throw std::invalid_argument("compact wire invalid npc position");
            }
            out.yaw = dequantizeYawRadians(r.u16());
            if (hasVelocity)
            {
                if (wideVelocity)
                {
                    for (std::size_t axis = 0; axis < 3; ++axis)
                    {
                        out.velocity[axis] = r.f32();
                        if (!validFiniteFloat(out.velocity[axis], 50000.f))
                            throw std::invalid_argument("compact wire invalid npc velocity");
                    }
                }
                else
                {
                    for (std::size_t axis = 0; axis < 3; ++axis)
                    {
                        out.velocity[axis] = static_cast<float>(r.i16()) * 0.25f;
                        if (!validFiniteFloat(out.velocity[axis], 4096.f))
                            throw std::invalid_argument("compact wire invalid quantized npc velocity");
                    }
                }
            }
            if (hasLocomotion)
            {
                const auto mode = r.u8();
                if (mode > static_cast<std::uint8_t>(LocomotionMode::Jump)
                    || mode == static_cast<std::uint8_t>(LocomotionMode::Walk))
                    throw std::invalid_argument("compact wire invalid npc locomotion mode");
                out.locomotion = static_cast<LocomotionMode>(mode);
            }
            if (hasIdleAnim)
            {
                const auto idle = r.u8();
                if (idle < 2 || idle > 9)
                    throw std::invalid_argument("compact wire invalid npc idle animation");
                out.idleAnim = idle;
            }
            if (hasHeadTrack)
            {
                out.headTracking = true;
                out.headYaw = dequantizeYawRadians(r.u16());
                out.headPitch = dequantizeYawRadians(r.u16());
            }
            return out;
        }

        void writeCombatVitals(Writer& w, const CompactCombatVitalsDelta& value, ServerTick baseTick)
        {
            const bool revDiffers = value.combatRevision != baseTick.value();
            std::uint8_t meta = static_cast<std::uint8_t>((value.kind == 1 ? 0x01u : 0x00u)
                | (value.dead ? 0x02u : 0x00u) | (value.knockout.has_value() ? 0x04u : 0x00u)
                | (revDiffers ? 0x08u : 0x00u));
            std::uint8_t fieldMask = 0;
            if (value.health) fieldMask |= 0x01u;
            if (value.maximumHealth) fieldMask |= 0x02u;
            if (value.fatigue) fieldMask |= 0x04u;
            if (value.maximumFatigue) fieldMask |= 0x08u;
            if (value.magicka) fieldMask |= 0x10u;
            if (value.maximumMagicka) fieldMask |= 0x20u;
            w.u8(meta);
            w.u8(fieldMask);
            if (value.kind == 1)
                w.varu(value.id);
            else
                w.compactRefId(value.id);
            if (revDiffers)
                w.varu(value.combatRevision);
            if (value.health) w.f32(*value.health);
            if (value.maximumHealth) w.f32(*value.maximumHealth);
            if (value.fatigue) w.f32(*value.fatigue);
            if (value.maximumFatigue) w.f32(*value.maximumFatigue);
            if (value.magicka) w.f32(*value.magicka);
            if (value.maximumMagicka) w.f32(*value.maximumMagicka);
            if (value.knockout)
            {
                const std::uint8_t kflags = static_cast<std::uint8_t>((value.knockout->state & 0x03u)
                    | (value.knockout->paralyzed ? 0x04u : 0x00u)
                    | (value.knockout->frame != 0 ? 0x08u : 0x00u));
                w.u8(kflags);
                if (value.knockout->frame != 0)
                    w.u16(value.knockout->frame);
            }
        }

        CompactCombatVitalsDelta readCombatVitals(Reader& r, ServerTick baseTick)
        {
            CompactCombatVitalsDelta out;
            const auto meta = r.u8();
            const auto fieldMask = r.u8();
            if ((meta & ~0x0fu) != 0 || (fieldMask & ~0x3fu) != 0)
                throw std::invalid_argument("compact wire invalid combat flags");
            out.kind = (meta & 0x01u) != 0 ? 1 : 2;
            out.dead = (meta & 0x02u) != 0;
            const bool hasKnockout = (meta & 0x04u) != 0;
            const bool revDiffers = (meta & 0x08u) != 0;
            out.id = out.kind == 1 ? r.varu() : r.compactRefId();
            if (out.id == 0)
                throw std::invalid_argument("compact wire zero combat id");
            out.combatRevision = revDiffers ? r.varu() : baseTick.value();
            if (out.combatRevision == 0)
                throw std::invalid_argument("compact wire zero combat revision");
            const auto readStat = [&](float minVal, float maxVal) {
                const float v = r.f32();
                if (!std::isfinite(v) || v < minVal || v > maxVal)
                    throw std::invalid_argument("compact wire invalid combat stat");
                return v;
            };
            if ((fieldMask & 0x01u) != 0) out.health = readStat(-1e7f, 1e7f);
            if ((fieldMask & 0x02u) != 0) out.maximumHealth = readStat(0.f, 1e7f);
            if ((fieldMask & 0x04u) != 0) out.fatigue = readStat(-1e7f, 1e7f);
            if ((fieldMask & 0x08u) != 0) out.maximumFatigue = readStat(0.f, 1e7f);
            if ((fieldMask & 0x10u) != 0) out.magicka = readStat(-1e6f, 1e6f);
            if ((fieldMask & 0x20u) != 0) out.maximumMagicka = readStat(0.f, 1e6f);
            if (hasKnockout)
            {
                const auto kflags = r.u8();
                if ((kflags & ~0x0fu) != 0)
                    throw std::invalid_argument("compact wire invalid knockout flags");
                KnockoutSnapshot k;
                k.state = kflags & 0x03u;
                k.paralyzed = (kflags & 0x04u) != 0;
                if ((kflags & 0x08u) != 0)
                    k.frame = r.u16();
                if (k.state > 3 || k.frame >= 1800 || (k.state < 2 && k.frame != 0)
                    || (out.dead && (k.state >= 2 || k.paralyzed)))
                    throw std::invalid_argument("compact wire invalid knockout state");
                out.knockout = k;
            }
            return out;
        }

        void writePresentation(Writer& w, const CompactPresentationDelta& delta)
        {
            const auto& p = delta.snapshot;
            const bool isPlayer = p.kind == 1;
            const bool nonDefaultLife = p.life != 1;
            std::uint8_t headerFlags = static_cast<std::uint8_t>((isPlayer ? 0x01u : 0x00u)
                | (p.dead ? 0x02u : 0x00u) | (p.werewolf ? 0x04u : 0x00u)
                | ((p.drawState & 0x03u) << 3u) | (p.movementOwned ? 0x20u : 0x00u)
                | (nonDefaultLife ? 0x40u : 0x00u) | (delta.resetToIdle ? 0x80u : 0x00u));
            w.u8(headerFlags);
            if (isPlayer)
                w.varu(p.id);
            else
                w.compactRefId(p.id);
            if (nonDefaultLife)
                w.varu(p.life);
            if (delta.resetToIdle)
                return;

            const bool hasSwing = p.phase != 0 || p.action != 0;
            const bool hasBody = p.bodyState != 1 || p.bodyAction != 0 || p.bodyStop != 0 || p.dead;
            const bool hasCast = p.cast != 0;
            const bool hasCharge = p.chargeState != 0;
            const bool hasVis = std::ranges::any_of(p.visibility, [](float v) { return v != 0.f; });
            const bool hasMov = std::ranges::any_of(p.movement, [](float v) { return v != 0.f; });
            const bool hasVfx = !p.visualEffects.empty();
            const bool hasTk = p.telekinesis != 0.f;
            const bool hasGroup = !p.group.empty();

            std::uint8_t sectionMask = 0;
            if (hasSwing) sectionMask |= 0x01u;
            if (hasBody) sectionMask |= 0x02u;
            if (hasCast) sectionMask |= 0x04u;
            if (hasCharge) sectionMask |= 0x08u;
            if (hasVis) sectionMask |= 0x10u;
            if (hasMov) sectionMask |= 0x20u;
            if (hasVfx) sectionMask |= 0x40u;
            if (hasTk || hasGroup) sectionMask |= 0x80u;
            w.u8(sectionMask);

            if (hasSwing)
            {
                w.varu(p.action);
                w.u8(static_cast<std::uint8_t>((p.phase & 0x07u) | ((p.direction & 0x03u) << 3u)));
                w.u16(quantizeUnitFloat(p.strength));
                w.u16(quantizeUnitFloat(p.completion));
                w.f32(p.rate);
            }
            if (hasBody)
            {
                w.varu(p.bodyAction);
                w.u8(static_cast<std::uint8_t>((p.bodyState & 0x07u) | ((p.hitGroup & 0x1fu) << 3u)));
                w.f32(p.bodyFrame);
                w.u16(p.bodyStop);
                if (p.loopStart != 0 || p.loopStop != 0)
                {
                    w.u8(1);
                    w.u16(p.loopStart);
                    w.u16(p.loopStop);
                }
                else
                    w.u8(0);
            }
            if (hasCast)
            {
                w.varu(p.cast);
                w.u8(static_cast<std::uint8_t>((p.castPhase & 0x07u) | ((p.castRange & 0x03u) << 3u)));
                w.u16(p.castElapsed);
                w.u16(p.castRelease);
                w.u16(p.castStop);
            }
            if (hasCharge)
            {
                w.u8(p.chargeState);
                w.u16(quantizeUnitFloat(p.chargeCompletion));
            }
            if (hasVis)
            {
                std::uint8_t mask = 0;
                for (std::size_t i = 0; i < 8; ++i)
                    if (p.visibility[i] != 0.f)
                        mask |= static_cast<std::uint8_t>(1u << i);
                w.u8(mask);
                for (std::size_t i = 0; i < 8; ++i)
                    if (p.visibility[i] != 0.f)
                        w.f32(p.visibility[i]);
            }
            if (hasMov)
            {
                std::uint8_t mask = 0;
                for (std::size_t i = 0; i < 8; ++i)
                    if (p.movement[i] != 0.f)
                        mask |= static_cast<std::uint8_t>(1u << i);
                w.u8(mask);
                for (std::size_t i = 0; i < 8; ++i)
                    if (p.movement[i] != 0.f)
                        w.f32(p.movement[i]);
            }
            if (hasVfx)
            {
                w.varu(p.visualEffects.size());
                for (const auto vfx : p.visualEffects)
                    w.u16(vfx);
            }
            if (hasTk || hasGroup)
            {
                w.u8(static_cast<std::uint8_t>((hasTk ? 0x01u : 0x00u) | (hasGroup ? 0x02u : 0x00u)));
                if (hasTk)
                    w.f32(p.telekinesis);
                if (hasGroup)
                    w.string(p.group);
            }
        }

        CompactPresentationDelta readPresentation(Reader& r)
        {
            CompactPresentationDelta delta;
            auto& p = delta.snapshot;
            const auto headerFlags = r.u8();
            p.kind = (headerFlags & 0x01u) != 0 ? 1 : 2;
            p.dead = (headerFlags & 0x02u) != 0;
            p.werewolf = (headerFlags & 0x04u) != 0;
            p.drawState = (headerFlags >> 3u) & 0x03u;
            p.movementOwned = (headerFlags & 0x20u) != 0;
            const bool nonDefaultLife = (headerFlags & 0x40u) != 0;
            delta.resetToIdle = (headerFlags & 0x80u) != 0;
            p.id = p.kind == 1 ? r.varu() : r.compactRefId();
            p.life = nonDefaultLife ? r.varu() : 1;
            if (!p.id || !p.life || p.drawState > 2 || (p.dead && p.drawState != 0))
                throw std::invalid_argument("compact wire invalid presentation header");
            if (delta.resetToIdle)
                return delta;

            const auto sectionMask = r.u8();
            if ((sectionMask & 0x01u) != 0)
            {
                p.action = r.varu();
                const auto sd = r.u8();
                p.phase = sd & 0x07u;
                p.direction = (sd >> 3u) & 0x03u;
                p.strength = dequantizeUnitFloat(r.u16());
                p.completion = dequantizeUnitFloat(r.u16());
                p.rate = r.f32();
                if (p.phase > 4 || p.direction > 2 || !std::isfinite(p.rate) || p.rate < 0.f || p.rate > 1000.f)
                    throw std::invalid_argument("compact wire invalid swing presentation");
            }
            if ((sectionMask & 0x02u) != 0)
            {
                p.bodyAction = r.varu();
                const auto bh = r.u8();
                p.bodyState = bh & 0x07u;
                p.hitGroup = (bh >> 3u) & 0x1fu;
                p.bodyFrame = r.f32();
                p.bodyStop = r.u16();
                const auto hasLoop = r.u8();
                if (hasLoop > 1)
                    throw std::invalid_argument("compact wire invalid body loop flag");
                if (hasLoop == 1)
                {
                    p.loopStart = r.u16();
                    p.loopStop = r.u16();
                }
                if (p.bodyState < 1 || p.bodyState > 4 || p.hitGroup > 16 || p.bodyStop >= 1800
                    || !std::isfinite(p.bodyFrame) || p.bodyFrame < 0.f || p.bodyFrame > p.bodyStop
                    || p.loopStart > p.loopStop || p.loopStop > p.bodyStop)
                    throw std::invalid_argument("compact wire invalid body presentation");
            }
            if ((sectionMask & 0x04u) != 0)
            {
                p.cast = r.varu();
                const auto cr = r.u8();
                p.castPhase = cr & 0x07u;
                p.castRange = (cr >> 3u) & 0x03u;
                p.castElapsed = r.u16();
                p.castRelease = r.u16();
                p.castStop = r.u16();
                if (p.cast == 0 || p.dead || p.bodyState != 1 || p.castPhase < 1 || p.castPhase > 5
                    || p.castRange > 2 || !p.castRelease || p.castRelease >= p.castStop || p.castStop > 1800
                    || p.castElapsed >= p.castStop)
                    throw std::invalid_argument("compact wire invalid cast presentation");
            }
            if ((sectionMask & 0x08u) != 0)
            {
                p.chargeState = r.u8();
                p.chargeCompletion = dequantizeUnitFloat(r.u16());
                if (p.chargeState > 5 || (p.dead && p.chargeState != 0))
                    throw std::invalid_argument("compact wire invalid charge presentation");
            }
            if ((sectionMask & 0x10u) != 0)
            {
                const auto mask = r.u8();
                for (std::size_t i = 0; i < 8; ++i)
                    if ((mask & (1u << i)) != 0)
                    {
                        p.visibility[i] = r.f32();
                        if (!std::isfinite(p.visibility[i]) || p.visibility[i] < 0.f || p.visibility[i] > 512000.f)
                            throw std::invalid_argument("compact wire invalid visibility magnitude");
                    }
            }
            if ((sectionMask & 0x20u) != 0)
            {
                const auto mask = r.u8();
                for (std::size_t i = 0; i < 8; ++i)
                    if ((mask & (1u << i)) != 0)
                    {
                        p.movement[i] = r.f32();
                        if (!p.movementOwned || !std::isfinite(p.movement[i]) || p.movement[i] < 0.f
                            || p.movement[i] > 512000.f)
                            throw std::invalid_argument("compact wire invalid movement magnitude");
                    }
            }
            if ((sectionMask & 0x40u) != 0)
            {
                const auto n = r.count(143);
                p.visualEffects.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                {
                    const auto vfx = r.u16();
                    if (vfx >= 143 || (i != 0 && p.visualEffects[i - 1] >= vfx))
                        throw std::invalid_argument("compact wire invalid visual effect");
                    p.visualEffects.push_back(vfx);
                }
            }
            if ((sectionMask & 0x80u) != 0)
            {
                const auto ext = r.u8();
                if ((ext & ~0x03u) != 0)
                    throw std::invalid_argument("compact wire invalid ext presentation flags");
                if ((ext & 0x01u) != 0)
                {
                    p.telekinesis = r.f32();
                    if (!std::isfinite(p.telekinesis) || p.telekinesis < 0.f || p.telekinesis > 512000.f)
                        throw std::invalid_argument("compact wire invalid telekinesis");
                }
                if ((ext & 0x02u) != 0)
                {
                    p.group = r.string(64, false);
                    if (!std::ranges::all_of(p.group, [](unsigned char ch) {
                            return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
                        }))
                        throw std::invalid_argument("compact wire invalid animation group");
                }
            }
            if (p.phase && (!p.action || p.group.empty()))
                throw std::invalid_argument("compact wire swing missing group");
            return delta;
        }

        void writeSelfHeader(Writer& w, const CompactWorldSelfHeader& h, ServerTick baseTick)
        {
            std::uint8_t mask = 0;
            if (h.acknowledgedCommandSequence) mask |= 0x01u;
            if (h.selfSpatial) mask |= 0x02u;
            if (h.selfPhysics) mask |= 0x04u;
            if (h.selfCombat) mask |= 0x08u;
            if (h.projectilesPresent) mask |= 0x10u;
            if (h.magicProjectilesPresent) mask |= 0x20u;
            if (!h.removedCombatPlayers.empty()) mask |= 0x40u;
            if (!h.removedCombatActors.empty()) mask |= 0x80u;
            w.u8(mask);

            if (h.acknowledgedCommandSequence)
                w.varu(h.acknowledgedCommandSequence->value());
            if (h.selfSpatial)
                writePlayerSpatial(w, *h.selfSpatial);
            if (h.selfPhysics)
            {
                const auto& phy = *h.selfPhysics;
                for (float v : phy.inertia) w.f32(v);
                for (float v : phy.lastStuckPosition) w.f32(v);
                w.f32(phy.fallHeight);
                w.f32(phy.breath);
                w.varu(phy.stuckFrames);
                w.varu(phy.consumedCommand);
                const std::uint8_t b = static_cast<std::uint8_t>((phy.grounded ? 0x01u : 0u)
                    | (phy.slope ? 0x02u : 0u) | (phy.walkingOnWater ? 0x04u : 0u)
                    | (phy.jumpHeld ? 0x08u : 0u) | (phy.blocked ? 0x10u : 0u));
                w.u8(b);
            }
            if (h.selfCombat)
                writeCombatVitals(w, *h.selfCombat, baseTick);
            if (h.projectilesPresent)
            {
                w.varu(h.projectiles.size());
                for (const auto& p : h.projectiles)
                {
                    w.u8(static_cast<std::uint8_t>((p.casterKind == 2 ? 0x01u : 0u) | ((p.terminal & 0x03u) << 1u)));
                    if (p.casterKind == 1) w.varu(p.caster); else w.compactRefId(p.caster);
                    w.varu(p.casterLife);
                    w.varu(p.command);
                    w.varu(p.releaseTick);
                    w.string(p.record);
                    for (float v : p.position) w.f32(v);
                    for (float v : p.velocity) w.f32(v);
                }
            }
            if (h.magicProjectilesPresent)
            {
                w.varu(h.magicProjectiles.size());
                for (const auto& p : h.magicProjectiles)
                {
                    w.u8(static_cast<std::uint8_t>((p.casterKind == 2 ? 0x01u : 0u) | ((p.sourceKind & 0x01u) << 1u)));
                    if (p.casterKind == 1) w.varu(p.caster); else w.compactRefId(p.caster);
                    w.varu(p.casterLife);
                    w.varu(p.command);
                    w.string(p.record);
                    for (float v : p.position) w.f32(v);
                    for (float v : p.velocity) w.f32(v);
                }
            }
            if (!h.removedCombatPlayers.empty())
            {
                w.varu(h.removedCombatPlayers.size());
                for (const auto id : h.removedCombatPlayers)
                    w.varu(id.value());
            }
            if (!h.removedCombatActors.empty())
            {
                w.varu(h.removedCombatActors.size());
                for (const auto id : h.removedCombatActors)
                    w.compactRefId(id.value());
            }
        }

        CompactWorldSelfHeader readSelfHeader(Reader& r, ServerTick baseTick)
        {
            CompactWorldSelfHeader h;
            const auto mask = r.u8();
            if ((mask & 0x01u) != 0)
                h.acknowledgedCommandSequence = r.strongVaru<CommandSequence>();
            if ((mask & 0x02u) != 0)
                h.selfSpatial = readPlayerSpatial(r);
            if ((mask & 0x04u) != 0)
            {
                PlayerPhysicsBaseline phy;
                for (float& v : phy.inertia) v = r.f32();
                for (float& v : phy.lastStuckPosition) v = r.f32();
                phy.fallHeight = r.f32();
                phy.breath = r.f32();
                const auto stuck = r.varu();
                if (stuck > std::numeric_limits<std::uint32_t>::max())
                    throw std::invalid_argument("compact wire invalid stuck frames");
                phy.stuckFrames = static_cast<std::uint32_t>(stuck);
                phy.consumedCommand = r.varu();
                const auto b = r.u8();
                if ((b & ~0x1fu) != 0)
                    throw std::invalid_argument("compact wire invalid physics bools");
                phy.grounded = (b & 0x01u) != 0;
                phy.slope = (b & 0x02u) != 0;
                phy.walkingOnWater = (b & 0x04u) != 0;
                phy.jumpHeld = (b & 0x08u) != 0;
                phy.blocked = (b & 0x10u) != 0;
                if (!phy.valid())
                    throw std::invalid_argument("compact wire invalid physics baseline");
                h.selfPhysics = phy;
            }
            if ((mask & 0x08u) != 0)
                h.selfCombat = readCombatVitals(r, baseTick);
            if ((mask & 0x10u) != 0)
            {
                h.projectilesPresent = true;
                const auto n = r.count(MaximumReplicatedPhysicalProjectiles);
                h.projectiles.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                {
                    PhysicalProjectileSnapshot p;
                    const auto f = r.u8();
                    p.casterKind = (f & 0x01u) != 0 ? 2 : 1;
                    p.terminal = (f >> 1u) & 0x03u;
                    p.caster = p.casterKind == 1 ? r.varu() : r.compactRefId();
                    p.casterLife = r.varu();
                    p.command = r.varu();
                    p.releaseTick = r.varu();
                    p.record = r.string(256, false);
                    for (float& v : p.position)
                    {
                        v = r.f32();
                        if (!validFiniteFloat(v, 1e7f)) throw std::invalid_argument("compact wire projectile pos");
                    }
                    for (float& v : p.velocity)
                    {
                        v = r.f32();
                        if (!validFiniteFloat(v, 50000.f)) throw std::invalid_argument("compact wire projectile vel");
                    }
                    if (!p.caster || !p.casterLife || !p.command || !p.releaseTick || p.releaseTick > baseTick.value()
                        || p.terminal > 2)
                        throw std::invalid_argument("compact wire invalid projectile");
                    h.projectiles.push_back(std::move(p));
                }
            }
            if ((mask & 0x20u) != 0)
            {
                h.magicProjectilesPresent = true;
                const auto n = r.count(MaximumReplicatedMagicProjectiles);
                h.magicProjectiles.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                {
                    MagicProjectileSnapshot p;
                    const auto f = r.u8();
                    p.casterKind = (f & 0x01u) != 0 ? 2 : 1;
                    p.sourceKind = (f >> 1u) & 0x01u;
                    p.caster = p.casterKind == 1 ? r.varu() : r.compactRefId();
                    p.casterLife = r.varu();
                    p.command = r.varu();
                    p.record = r.string(256, false);
                    for (float& v : p.position)
                    {
                        v = r.f32();
                        if (!validFiniteFloat(v, 1e7f)) throw std::invalid_argument("compact wire magic proj pos");
                    }
                    for (float& v : p.velocity)
                    {
                        v = r.f32();
                        if (!validFiniteFloat(v, 50000.f)) throw std::invalid_argument("compact wire magic proj vel");
                    }
                    if (!p.caster || !p.casterLife || !p.command)
                        throw std::invalid_argument("compact wire invalid magic projectile");
                    h.magicProjectiles.push_back(std::move(p));
                }
            }
            if ((mask & 0x40u) != 0)
            {
                const auto n = r.count(MaximumCombatSnapshotPlayers);
                h.removedCombatPlayers.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                    h.removedCombatPlayers.push_back(r.strongVaru<PlayerId>());
            }
            if ((mask & 0x80u) != 0)
            {
                const auto n = r.count(MaximumCombatSnapshotActors);
                h.removedCombatActors.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                    h.removedCombatActors.push_back(r.strongRef<ActorId>());
            }
            return h;
        }
    }

    // -------------------------------------------------------------------------
    // 1. CompactPlayerControls
    // -------------------------------------------------------------------------
    std::vector<std::byte> encodeCompactPlayerControls(const CompactPlayerControls& value)
    {
        if (value.samples.empty() || value.samples.size() > MaximumCompactControlSamples
            || value.observedCanonicalRevision == 0 || value.expectedAuthorityEpoch == 0)
            return {};
        Writer w;
        w.bytes.reserve(64);
        w.u8(CompactWireVersion);
        w.u8(static_cast<std::uint8_t>(value.samples.size()));
        w.varu(value.observedCanonicalRevision);
        w.varu(value.expectedAuthorityEpoch);
        for (std::size_t i = 0; i < value.samples.size(); ++i)
        {
            const auto& s = value.samples[i];
            if (!s.controls.valid() || s.inputSequence == 0 || s.inputTick == 0 || s.mode == LocomotionMode::Jump)
                return {};
            if (i == 0)
            {
                w.varu(s.inputSequence);
                w.varu(s.inputTick);
            }
            else
            {
                const auto& prev = value.samples[i - 1];
                if (s.inputSequence <= prev.inputSequence || s.inputTick <= prev.inputTick)
                    return {};
                w.varu(s.inputSequence - prev.inputSequence);
                w.varu(s.inputTick - prev.inputTick);
            }
            w.i16(s.controls.right);
            w.i16(s.controls.forward);
            w.i16(s.controls.vertical);
            w.u32(s.rootFacing.value());
            w.u32(s.controls.pitch.value());
            const std::uint8_t packed = static_cast<std::uint8_t>(
                (static_cast<std::uint8_t>(s.mode) & 0x03u)
                | (s.controls.jump ? 0x04u : 0x00u)
                | ((s.controls.drawState & 0x03u) << 3u)
                | ((s.controls.attackIntent & 0x07u) << 5u));
            w.u8(packed);
        }
        return w.bytes.size() <= 256 ? std::move(w.bytes) : std::vector<std::byte>{};
    }

    std::optional<CompactPlayerControls> decodeCompactPlayerControls(std::span<const std::byte> bytes)
    try
    {
        if (bytes.empty() || bytes.size() > 256)
            return std::nullopt;
        Reader r(bytes);
        if (r.u8() != CompactWireVersion)
            return std::nullopt;
        const auto sampleCount = r.u8();
        if (sampleCount == 0 || sampleCount > MaximumCompactControlSamples)
            return std::nullopt;
        CompactPlayerControls out;
        out.observedCanonicalRevision = r.varu();
        out.expectedAuthorityEpoch = r.varu();
        if (out.observedCanonicalRevision == 0 || out.expectedAuthorityEpoch == 0)
            return std::nullopt;
        out.samples.reserve(sampleCount);
        for (std::uint8_t i = 0; i < sampleCount; ++i)
        {
            CompactControlInput s;
            if (i == 0)
            {
                const auto seq = r.varu();
                const auto tick = r.varu();
                if (seq == 0 || seq > MaximumLocomotionInputOrdinal || tick == 0 || tick > MaximumLocomotionInputOrdinal)
                    return std::nullopt;
                s.inputSequence = static_cast<std::uint32_t>(seq);
                s.inputTick = static_cast<std::uint32_t>(tick);
            }
            else
            {
                const auto dSeq = r.varu();
                const auto dTick = r.varu();
                const auto prevSeq = static_cast<std::uint64_t>(out.samples.back().inputSequence);
                const auto prevTick = static_cast<std::uint64_t>(out.samples.back().inputTick);
                if (dSeq == 0 || dTick == 0 || prevSeq + dSeq > MaximumLocomotionInputOrdinal
                    || prevTick + dTick > MaximumLocomotionInputOrdinal)
                    return std::nullopt;
                s.inputSequence = static_cast<std::uint32_t>(prevSeq + dSeq);
                s.inputTick = static_cast<std::uint32_t>(prevTick + dTick);
            }
            s.controls.right = r.i16();
            s.controls.forward = r.i16();
            s.controls.vertical = r.i16();
            s.rootFacing = Turn32::fromValue(r.u32());
            s.controls.pitch = Turn32::fromValue(r.u32());
            const auto packed = r.u8();
            s.mode = static_cast<LocomotionMode>(packed & 0x03u);
            s.controls.jump = (packed & 0x04u) != 0;
            s.controls.drawState = (packed >> 3u) & 0x03u;
            s.controls.attackIntent = (packed >> 5u) & 0x07u;
            if (s.mode == LocomotionMode::Jump || !s.controls.valid())
                return std::nullopt;
            out.samples.push_back(s);
        }
        if (!r.empty())
            return std::nullopt;
        return out;
    }
    catch (...)
    {
        return std::nullopt;
    }

    // -------------------------------------------------------------------------
    // 2. ReliableDoorStateUpdate
    // -------------------------------------------------------------------------
    std::vector<std::byte> encodeReliableDoorStateUpdate(const ReliableDoorStateUpdate& value)
    {
        if (value.doors.empty() || value.doors.size() > MaximumCompactDoorUpdates)
            return {};
        Writer w;
        w.bytes.reserve(32 + value.doors.size() * 24);
        w.u8(CompactWireVersion);
        w.varu(value.serverTick.value());
        w.varu(value.canonicalRevision.value());
        w.cell(value.cell);
        w.varu(value.doors.size());
        for (std::size_t i = 0; i < value.doors.size(); ++i)
        {
            const auto& d = value.doors[i];
            if (!(d.placement >> 63u) || !d.motion || !std::isfinite(d.angle) || !std::isfinite(d.stepSeconds)
                || d.stepSeconds <= 0.f || d.stepSeconds > 1.f || d.direction > 2 || (!d.direction && d.blocked)
                || d.lockLevel > 1000 || !d.contactRevision
                || (i != 0 && value.doors[i - 1].placement >= d.placement))
                return {};
            w.door(d);
        }
        return w.bytes.size() <= 4096 ? std::move(w.bytes) : std::vector<std::byte>{};
    }

    std::optional<ReliableDoorStateUpdate> decodeReliableDoorStateUpdate(std::span<const std::byte> bytes)
    try
    {
        if (bytes.empty() || bytes.size() > 4096)
            return std::nullopt;
        Reader r(bytes);
        if (r.u8() != CompactWireVersion)
            return std::nullopt;
        ReliableDoorStateUpdate out;
        out.serverTick = r.strongVaru<ServerTick>();
        out.canonicalRevision = r.strongVaru<CanonicalRevision>();
        out.cell = r.cell();
        const auto count = r.count(MaximumCompactDoorUpdates);
        if (count == 0)
            return std::nullopt;
        out.doors.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
        {
            auto d = r.door();
            if (i != 0 && out.doors.back().placement >= d.placement)
                return std::nullopt;
            out.doors.push_back(d);
        }
        if (!r.empty())
            return std::nullopt;
        return out;
    }
    catch (...)
    {
        return std::nullopt;
    }

    // -------------------------------------------------------------------------
    // 3. ReliableEquipmentUpdate
    // -------------------------------------------------------------------------
    std::vector<std::byte> encodeReliableEquipmentUpdate(const ReliableEquipmentUpdate& value)
    {
        if (!value.physicalScope || value.members.size() > MaximumEquipmentSnapshotPlayers
            || value.actors.size() > MaximumEquipmentSnapshotActors
            || value.appearances.size() > MaximumEquipmentSnapshotPlayers
            || value.hiddenActors.size() > MaximumEquipmentSnapshotActors
            || value.removedPlayers.size() > MaximumEquipmentSnapshotPlayers
            || value.removedActors.size() > MaximumEquipmentSnapshotActors
            || (value.activeEffects && value.activeEffects->size() > MaximumReplicatedActiveMagicEffects)
            || value.voiceCues.size() > MaximumReplicatedVoiceCues
            || value.notifications.size() > MaximumReplicatedNotifications
            || (value.jailServed
                && (!value.jailServed->days || value.jailServed->days > 100000
                    || value.jailServed->messages.size() > MaximumReplicatedJailMessages))
            || (value.selfCrimeState
                && (value.selfCrimeState->bounty < 0 || value.selfCrimeState->bounty > 10'000'000
                    || (value.selfCrimeState->forcedDrawState && *value.selfCrimeState->forcedDrawState > 2)))
            || (value.pickpocketSession
                && (!(value.pickpocketSession->actorId >> 63u) || !value.pickpocketSession->life)))
            return {};
        Writer w;
        w.u8(CompactWireVersion);
        const bool hasExt2 = !value.voiceCues.empty() || !value.notifications.empty()
            || value.pickpocketSession.has_value();
        const bool hasExt = value.selfSkills.has_value() || !value.removedPlayers.empty()
            || !value.removedActors.empty() || value.activeEffects.has_value()
            || value.selfAllSkills.has_value() || value.selfCrimeState.has_value()
            || value.jailServed.has_value() || hasExt2;
        std::uint8_t flags = static_cast<std::uint8_t>((value.completeBaseline ? 0x01u : 0u)
            | (value.characterBodies ? 0x02u : 0u) | (value.physicalScope != 1 ? 0x04u : 0u)
            | (value.hiddenActorsPresent ? 0x08u : 0u) | (!value.members.empty() ? 0x10u : 0u)
            | (!value.actors.empty() ? 0x20u : 0u) | (!value.appearances.empty() ? 0x40u : 0u)
            | (hasExt ? 0x80u : 0u));
        w.u8(flags);
        w.varu(value.serverTick.value());
        w.varu(value.canonicalRevision.value());
        if (value.physicalScope != 1)
            w.varu(value.physicalScope);
        if (value.hiddenActorsPresent)
        {
            w.varu(value.hiddenActors.size());
            for (const auto id : value.hiddenActors)
                w.compactRefId(id);
        }
        if (!value.members.empty())
        {
            w.varu(value.members.size());
            for (const auto& member : value.members)
            {
                w.varu(member.player.value());
                w.sparseEquipmentSlots(member.slots);
            }
        }
        if (!value.actors.empty())
        {
            w.varu(value.actors.size());
            for (const auto& actor : value.actors)
            {
                w.compactRefId(actor.actor.value());
                w.sparseEquipmentSlots(actor.slots);
            }
        }
        if (!value.appearances.empty())
        {
            w.varu(value.appearances.size());
            for (const auto& app : value.appearances)
            {
                w.varu(app.player.value());
                w.varu(app.appearance.race.value());
                w.varu(app.appearance.head.value());
                w.varu(app.appearance.hair.value());
                w.u8(static_cast<std::uint8_t>(app.appearance.sex));
            }
        }
        if ((flags & 0x80u) != 0)
        {
            const std::uint8_t ext = static_cast<std::uint8_t>((value.selfSkills.has_value() ? 0x01u : 0u)
                | (!value.removedPlayers.empty() ? 0x02u : 0u) | (!value.removedActors.empty() ? 0x04u : 0u)
                | (value.activeEffects.has_value() ? 0x08u : 0u)
                | (value.selfAllSkills.has_value() ? 0x10u : 0u)
                | (value.selfCrimeState.has_value() ? 0x20u : 0u)
                | (value.jailServed.has_value() ? 0x40u : 0u)
                | (hasExt2 ? 0x80u : 0u));
            w.u8(ext);
            if (value.selfSkills)
            {
                for (std::size_t i = 0; i < value.selfSkills->size(); ++i)
                {
                    const auto& s = (*value.selfSkills)[i];
                    if (static_cast<std::size_t>(s.skill) != i || !std::isfinite(s.value) || s.value < 0.f
                        || s.value > 1e6f || !std::isfinite(s.progress) || s.progress < 0.f || s.progress >= 1.f)
                        return {};
                    w.f32(s.value);
                    w.f32(s.progress);
                }
            }
            if (!value.removedPlayers.empty())
            {
                w.varu(value.removedPlayers.size());
                for (const auto id : value.removedPlayers)
                    w.varu(id.value());
            }
            if (!value.removedActors.empty())
            {
                w.varu(value.removedActors.size());
                for (const auto id : value.removedActors)
                    w.compactRefId(id.value());
            }
            if (value.activeEffects)
            {
                w.varu(value.activeEffects->size());
                for (const auto& e : *value.activeEffects)
                {
                    if (!e.sourceId || !e.targetId || e.endTick <= e.startTick
                        || !std::isfinite(e.magnitudePerSecond) || e.magnitudePerSecond < 0.f
                        || static_cast<std::uint8_t>(e.sourceKind)
                            > static_cast<std::uint8_t>(MagicUseSourceKind::EnchantedItem)
                        || (e.targetKind != MagicUseTargetKind::Player && e.targetKind != MagicUseTargetKind::Actor)
                        || static_cast<std::uint8_t>(e.effectKind)
                            >= static_cast<std::uint8_t>(DirectMagicEffectKind::Dispel))
                        return {};
                    w.varu(e.instanceId.value());
                    w.varu(e.casterPlayerId.value());
                    w.u8(static_cast<std::uint8_t>(e.sourceKind));
                    w.varu(e.sourceId);
                    w.u8(static_cast<std::uint8_t>(e.targetKind));
                    w.compactRefId(e.targetId);
                    w.u8(static_cast<std::uint8_t>(e.effectKind));
                    w.f32(e.magnitudePerSecond);
                    w.varu(e.startTick.value());
                    w.varu(e.endTick.value() - e.startTick.value());
                }
            }
            if (value.selfAllSkills)
            {
                for (const auto& s : *value.selfAllSkills)
                {
                    if (!std::isfinite(s.value) || s.value < 0.f || s.value > 1e6f
                        || !std::isfinite(s.progress) || s.progress < 0.f || s.progress >= 1.f)
                        return {};
                    w.f32(s.value);
                    w.f32(s.progress);
                }
            }
            if (value.selfCrimeState)
            {
                const auto& c = *value.selfCrimeState;
                const std::uint8_t cFlags = static_cast<std::uint8_t>(
                    (c.movementLocked ? 0x01u : 0u) | (c.forcedDrawState.has_value() ? 0x02u : 0u));
                w.u8(cFlags);
                w.varu(static_cast<std::uint64_t>(c.bounty));
                if (c.forcedDrawState)
                    w.u8(*c.forcedDrawState);
            }
            if (value.jailServed)
            {
                const auto& j = *value.jailServed;
                w.varu(j.days);
                w.varu(j.messages.size());
                for (const auto& m : j.messages)
                {
                    if (!validText(m, 256))
                        return {};
                    w.string(m);
                }
            }
            if (hasExt2)
            {
                const std::uint8_t ext2 = static_cast<std::uint8_t>((!value.voiceCues.empty() ? 0x01u : 0u)
                    | (!value.notifications.empty() ? 0x02u : 0u)
                    | (value.pickpocketSession.has_value() ? 0x04u : 0u));
                w.u8(ext2);
                if (!value.voiceCues.empty())
                {
                    w.varu(value.voiceCues.size());
                    for (const auto& cue : value.voiceCues)
                    {
                        if (!(cue.actorId >> 63u) || !cue.life || cue.topicKind > 6
                            || !validText(cue.soundFile, 256) || !validText(cue.subtitle, 512)
                            || (cue.soundFile.empty() && cue.subtitle.empty()))
                            return {};
                        w.compactRefId(cue.actorId);
                        w.varu(cue.life);
                        w.u8(cue.topicKind);
                        w.string(cue.soundFile);
                        w.string(cue.subtitle);
                    }
                }
                if (!value.notifications.empty())
                {
                    w.varu(value.notifications.size());
                    for (const auto& n : value.notifications)
                    {
                        if (!validText(n, 256, false))
                            return {};
                        w.string(n);
                    }
                }
                if (value.pickpocketSession)
                {
                    w.compactRefId(value.pickpocketSession->actorId);
                    w.varu(value.pickpocketSession->life);
                    w.u8(value.pickpocketSession->open ? 1u : 0u);
                }
            }
        }
        return w.bytes.size() <= 65536 ? std::move(w.bytes) : std::vector<std::byte>{};
    }

    std::optional<ReliableEquipmentUpdate> decodeReliableEquipmentUpdate(std::span<const std::byte> bytes)
    try
    {
        if (bytes.empty() || bytes.size() > 65536)
            return std::nullopt;
        Reader r(bytes);
        if (r.u8() != CompactWireVersion)
            return std::nullopt;
        const auto flags = r.u8();
        ReliableEquipmentUpdate out;
        out.completeBaseline = (flags & 0x01u) != 0;
        out.characterBodies = (flags & 0x02u) != 0;
        out.hiddenActorsPresent = (flags & 0x08u) != 0;
        out.serverTick = r.strongVaru<ServerTick>();
        out.canonicalRevision = r.strongVaru<CanonicalRevision>();
        if ((flags & 0x04u) != 0)
        {
            out.physicalScope = r.varu();
            if (!out.physicalScope)
                return std::nullopt;
        }
        if (out.hiddenActorsPresent)
        {
            const auto n = r.count(MaximumEquipmentSnapshotActors);
            out.hiddenActors.reserve(n);
            for (std::size_t i = 0; i < n; ++i)
            {
                const auto id = r.compactRefId();
                if (!(id >> 63u))
                    return std::nullopt;
                out.hiddenActors.push_back(id);
            }
        }
        if ((flags & 0x10u) != 0)
        {
            const auto n = r.count(MaximumEquipmentSnapshotPlayers);
            out.members.reserve(n);
            for (std::size_t i = 0; i < n; ++i)
            {
                const auto player = r.strongVaru<PlayerId>();
                out.members.push_back({ player, r.sparseEquipmentSlots() });
            }
        }
        if ((flags & 0x20u) != 0)
        {
            const auto n = r.count(MaximumEquipmentSnapshotActors);
            out.actors.reserve(n);
            for (std::size_t i = 0; i < n; ++i)
            {
                const auto actor = r.strongRef<ContainerId>();
                out.actors.push_back({ actor, r.sparseEquipmentSlots() });
            }
        }
        if ((flags & 0x40u) != 0)
        {
            const auto n = r.count(MaximumEquipmentSnapshotPlayers);
            out.appearances.reserve(n);
            for (std::size_t i = 0; i < n; ++i)
            {
                const auto player = r.strongVaru<PlayerId>();
                const auto race = r.strongVaru<RaceRecordId>();
                const auto head = r.strongVaru<HeadRecordId>();
                const auto hair = r.strongVaru<HairRecordId>();
                const auto sex = r.u8();
                if (sex > 1)
                    return std::nullopt;
                out.appearances.push_back(
                    { player, CharacterAppearance{ race, head, hair, static_cast<CharacterSex>(sex) } });
            }
        }
        if ((flags & 0x80u) != 0)
        {
            const auto ext = r.u8();
            if ((ext & 0x01u) != 0)
            {
                std::array<CombatSkillSnapshot, ReplicatedCombatSkillCount> skills{};
                for (std::size_t i = 0; i < skills.size(); ++i)
                {
                    const float val = r.f32();
                    const float prog = r.f32();
                    if (!std::isfinite(val) || val < 0.f || val > 1e6f || !std::isfinite(prog) || prog < 0.f
                        || prog >= 1.f)
                        return std::nullopt;
                    skills[i] = { static_cast<ReplicatedCombatSkill>(i), val, prog };
                }
                out.selfSkills = skills;
            }
            if ((ext & 0x02u) != 0)
            {
                const auto n = r.count(MaximumEquipmentSnapshotPlayers);
                out.removedPlayers.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                    out.removedPlayers.push_back(r.strongVaru<PlayerId>());
            }
            if ((ext & 0x04u) != 0)
            {
                const auto n = r.count(MaximumEquipmentSnapshotActors);
                out.removedActors.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                    out.removedActors.push_back(r.strongRef<ContainerId>());
            }
            if ((ext & 0x08u) != 0)
            {
                const auto n = r.count(MaximumReplicatedActiveMagicEffects);
                std::vector<ActiveMagicEffectSnapshot> effects;
                effects.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                {
                    const auto instance = r.strongVaru<ActiveMagicEffectId>();
                    const auto caster = r.strongVaru<PlayerId>();
                    const auto sourceKind = r.u8();
                    const auto sourceId = r.varu();
                    const auto targetKind = r.u8();
                    const auto targetId = r.compactRefId();
                    const auto effectKind = r.u8();
                    const float mag = r.f32();
                    const auto startTick = r.strongVaru<ServerTick>();
                    const auto dur = r.varu();
                    if (!sourceId || !targetId || !dur || !std::isfinite(mag) || mag < 0.f
                        || sourceKind > static_cast<std::uint8_t>(MagicUseSourceKind::EnchantedItem)
                        || (targetKind != static_cast<std::uint8_t>(MagicUseTargetKind::Player)
                            && targetKind != static_cast<std::uint8_t>(MagicUseTargetKind::Actor))
                        || effectKind >= static_cast<std::uint8_t>(DirectMagicEffectKind::Dispel)
                        || startTick.value() > std::numeric_limits<std::uint64_t>::max() - dur)
                        return std::nullopt;
                    const auto endTick = ServerTick::fromValue(startTick.value() + dur);
                    if (!endTick)
                        return std::nullopt;
                    if (!effects.empty() && effects.back().instanceId >= instance)
                        return std::nullopt;
                    effects.push_back({ instance, caster, static_cast<MagicUseSourceKind>(sourceKind), sourceId,
                        static_cast<MagicUseTargetKind>(targetKind), targetId,
                        static_cast<DirectMagicEffectKind>(effectKind), mag, startTick, *endTick });
                }
                out.activeEffects = std::move(effects);
            }
            if ((ext & 0x10u) != 0)
            {
                std::array<AllSkillSnapshot, ReplicatedAllSkillCount> skills{};
                for (std::size_t i = 0; i < skills.size(); ++i)
                {
                    const float val = r.f32();
                    const float prog = r.f32();
                    if (!std::isfinite(val) || val < 0.f || val > 1e6f || !std::isfinite(prog) || prog < 0.f
                        || prog >= 1.f)
                        return std::nullopt;
                    skills[i] = { val, prog };
                }
                out.selfAllSkills = skills;
            }
            if ((ext & 0x20u) != 0)
            {
                const auto cFlags = r.u8();
                if ((cFlags & ~0x03u) != 0)
                    return std::nullopt;
                const auto rawBounty = r.varu();
                if (rawBounty > 10'000'000ull)
                    return std::nullopt;
                PlayerCrimeState crime;
                crime.bounty = static_cast<std::int32_t>(rawBounty);
                crime.movementLocked = (cFlags & 0x01u) != 0;
                if ((cFlags & 0x02u) != 0)
                {
                    const auto ds = r.u8();
                    if (ds > 2)
                        return std::nullopt;
                    crime.forcedDrawState = ds;
                }
                out.selfCrimeState = crime;
            }
            if ((ext & 0x40u) != 0)
            {
                JailServedCue jail;
                const auto days = r.varu();
                if (days == 0 || days > 100000ull)
                    return std::nullopt;
                jail.days = static_cast<std::uint32_t>(days);
                const auto n = r.count(MaximumReplicatedJailMessages);
                jail.messages.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                    jail.messages.push_back(r.string(256));
                out.jailServed = std::move(jail);
            }
            if ((ext & 0x80u) != 0)
            {
                const auto ext2 = r.u8();
                if ((ext2 & ~0x07u) != 0 || ext2 == 0)
                    return std::nullopt;
                if ((ext2 & 0x01u) != 0)
                {
                    const auto n = r.count(MaximumReplicatedVoiceCues);
                    if (n == 0)
                        return std::nullopt;
                    out.voiceCues.reserve(n);
                    for (std::size_t i = 0; i < n; ++i)
                    {
                        ActorVoiceCue cue;
                        cue.actorId = r.compactRefId();
                        cue.life = r.varu();
                        cue.topicKind = r.u8();
                        cue.soundFile = r.string(256);
                        cue.subtitle = r.string(512);
                        if (!(cue.actorId >> 63u) || !cue.life || cue.topicKind > 6
                            || (cue.soundFile.empty() && cue.subtitle.empty()))
                            return std::nullopt;
                        out.voiceCues.push_back(std::move(cue));
                    }
                }
                if ((ext2 & 0x02u) != 0)
                {
                    const auto n = r.count(MaximumReplicatedNotifications);
                    if (n == 0)
                        return std::nullopt;
                    out.notifications.reserve(n);
                    for (std::size_t i = 0; i < n; ++i)
                        out.notifications.push_back(r.string(256, false));
                }
                if ((ext2 & 0x04u) != 0)
                {
                    PickpocketSessionCue pp;
                    pp.actorId = r.compactRefId();
                    pp.life = r.varu();
                    const auto openFlag = r.u8();
                    if (!(pp.actorId >> 63u) || !pp.life || openFlag > 1)
                        return std::nullopt;
                    pp.open = openFlag != 0;
                    out.pickpocketSession = pp;
                }
            }
        }
        if (!r.empty())
            return std::nullopt;
        return out;
    }
    catch (...)
    {
        return std::nullopt;
    }

    // -------------------------------------------------------------------------
    // 4. ReliableGroundCellPatch
    // -------------------------------------------------------------------------
    std::vector<std::byte> encodeReliableGroundCellPatch(const ReliableGroundCellPatch& value)
    {
        if (value.items.size() > MaximumGroundItemBaselineChunkItems
            || value.nativePlacements.size() > MaximumGroundItemBaselineChunkItems
            || value.presentation.size() != (value.nativeWorld ? value.items.size() : 0)
            || value.teleportDoors.size() > 32 || value.doors.size() > 128
            || value.actorSpawns.size() > MaximumEquipmentSnapshotActors
            || value.removedContainers.size() > MaximumCompactRemovedContainers)
            return {};
        for (std::size_t i = 1; i < value.removedContainers.size(); ++i)
            if (value.removedContainers[i - 1] >= value.removedContainers[i])
                return {};
        Writer w;
        w.u8(CompactWireVersion);
        const std::uint8_t flags = static_cast<std::uint8_t>(
            (value.nativeWorld ? 0x01u : 0x00u) | (!value.removedContainers.empty() ? 0x02u : 0x00u));
        w.u8(flags);
        w.varu(value.serverTick.value());
        w.varu(value.canonicalRevision.value());
        w.cell(value.cell);
        w.varu(value.items.size());
        for (std::size_t i = 0; i < value.items.size(); ++i)
        {
            w.itemStack(value.items[i].stack);
            w.position3(value.items[i].position);
            w.varu(value.items[i].revision.value());
            if (value.nativeWorld)
            {
                const auto& pres = value.presentation[i];
                w.f32(pres.rotation[0]);
                w.f32(pres.rotation[1]);
                w.f32(pres.rotation[2]);
                w.f32(pres.scale);
            }
        }
        w.varu(value.nativePlacements.size());
        for (const auto id : value.nativePlacements)
            w.compactRefId(id);
        w.varu(value.teleportDoors.size());
        for (const auto id : value.teleportDoors)
            w.compactRefId(id);
        w.varu(value.doors.size());
        for (const auto& d : value.doors)
            w.door(d);
        w.varu(value.actorSpawns.size());
        for (const auto& sp : value.actorSpawns)
        {
            w.compactRefId(sp.placement);
            w.varu(sp.record);
        }
        if (!value.removedContainers.empty())
        {
            w.varu(value.removedContainers.size());
            for (const auto id : value.removedContainers)
                w.compactRefId(id.value());
        }
        return w.bytes.size() <= 65536 ? std::move(w.bytes) : std::vector<std::byte>{};
    }

    std::optional<ReliableGroundCellPatch> decodeReliableGroundCellPatch(std::span<const std::byte> bytes)
    try
    {
        if (bytes.empty() || bytes.size() > 65536)
            return std::nullopt;
        Reader r(bytes);
        if (r.u8() != CompactWireVersion)
            return std::nullopt;
        const auto flags = r.u8();
        if ((flags & ~0x03u) != 0)
            return std::nullopt;
        ReliableGroundCellPatch out;
        out.nativeWorld = (flags & 0x01u) != 0;
        const bool hasRemovedContainers = (flags & 0x02u) != 0;
        out.serverTick = r.strongVaru<ServerTick>();
        out.canonicalRevision = r.strongVaru<CanonicalRevision>();
        out.cell = r.cell();
        const auto itemCount = r.count(MaximumGroundItemBaselineChunkItems);
        out.items.reserve(itemCount);
        if (out.nativeWorld)
            out.presentation.reserve(itemCount);
        for (std::size_t i = 0; i < itemCount; ++i)
        {
            auto stack = r.itemStack();
            auto pos = r.position3();
            auto rev = r.strongVaru<WorldItemRevision>();
            if (i != 0 && out.items.back().stack.stackId >= stack.stackId)
                return std::nullopt;
            if (out.nativeWorld)
            {
                const float rx = r.f32(), ry = r.f32(), rz = r.f32(), sc = r.f32();
                if (!std::isfinite(rx) || !std::isfinite(ry) || !std::isfinite(rz) || !std::isfinite(sc) || sc <= 0.f)
                    return std::nullopt;
                out.presentation.push_back({ stack.stackId, { rx, ry, rz }, sc });
            }
            out.items.push_back({ std::move(stack), pos, rev });
        }
        const auto placementCount = r.count(MaximumGroundItemBaselineChunkItems);
        out.nativePlacements.reserve(placementCount);
        for (std::size_t i = 0; i < placementCount; ++i)
            out.nativePlacements.push_back(r.compactRefId());
        const auto teleportCount = r.count(32);
        out.teleportDoors.reserve(teleportCount);
        for (std::size_t i = 0; i < teleportCount; ++i)
            out.teleportDoors.push_back(r.compactRefId());
        const auto doorCount = r.count(128);
        out.doors.reserve(doorCount);
        for (std::size_t i = 0; i < doorCount; ++i)
            out.doors.push_back(r.door());
        const auto spawnCount = r.count(MaximumEquipmentSnapshotActors);
        out.actorSpawns.reserve(spawnCount);
        for (std::size_t i = 0; i < spawnCount; ++i)
        {
            const auto placement = r.compactRefId();
            const auto record = r.varu();
            out.actorSpawns.push_back({ placement, record });
        }
        if (hasRemovedContainers)
        {
            const auto removedCount = r.count(MaximumCompactRemovedContainers);
            if (removedCount == 0)
                return std::nullopt;
            out.removedContainers.reserve(removedCount);
            for (std::size_t i = 0; i < removedCount; ++i)
            {
                const auto cid = r.strongRef<ContainerId>();
                if (i != 0 && out.removedContainers.back() >= cid)
                    return std::nullopt;
                out.removedContainers.push_back(cid);
            }
        }
        if (!r.empty())
            return std::nullopt;
        return out;
    }
    catch (...)
    {
        return std::nullopt;
    }

    // -------------------------------------------------------------------------
    // 5. CompactWorldSnapshotChunk & Pre-Encoded Shared Entity Slices
    // -------------------------------------------------------------------------
    PreEncodedSlice encodeCompactPlayerSpatialSlice(const CompactPlayerSpatialDelta& value)
    {
        Writer w;
        w.bytes.reserve(40);
        writePlayerSpatial(w, value);
        return std::move(w.bytes);
    }

    PreEncodedSlice encodeCompactNpcMotionSlice(const CompactNpcMotionDelta& value, ServerTick baseTick)
    {
        Writer w;
        w.bytes.reserve(32);
        writeNpcMotion(w, value, baseTick);
        return std::move(w.bytes);
    }

    PreEncodedSlice encodeCompactCombatVitalsSlice(const CompactCombatVitalsDelta& value, ServerTick baseTick)
    {
        Writer w;
        w.bytes.reserve(32);
        writeCombatVitals(w, value, baseTick);
        return std::move(w.bytes);
    }

    PreEncodedSlice encodeCompactPresentationSlice(const CompactPresentationDelta& value)
    {
        Writer w;
        w.bytes.reserve(48);
        writePresentation(w, value);
        return std::move(w.bytes);
    }

    std::vector<std::vector<std::byte>> packCompactWorldSnapshotChunks(ServerTick serverTick,
        CanonicalRevision canonicalRevision, const std::optional<CompactWorldSelfHeader>& selfHeader,
        std::span<const std::span<const std::byte>> playerSlices,
        std::span<const std::span<const std::byte>> npcMotionSlices,
        std::span<const std::span<const std::byte>> combatSlices,
        std::span<const std::span<const std::byte>> presentationSlices, std::size_t maxChunkPayloadBytes)
    {
        const std::size_t budget = std::min(maxChunkPayloadBytes, CompactSnapshotMaximumPayloadBytes);
        if (budget < 64)
            return {};

        // Encode base tick/revision prefix once.
        Writer tickRevPrefix;
        tickRevPrefix.varu(serverTick.value());
        tickRevPrefix.varu(canonicalRevision.value());
        const std::size_t chunkHeaderFixed = 4 + tickRevPrefix.bytes.size();

        std::vector<std::byte> encodedSelf;
        if (selfHeader)
        {
            Writer sw;
            writeSelfHeader(sw, *selfHeader, serverTick);
            encodedSelf = std::move(sw.bytes);
            if (chunkHeaderFixed + encodedSelf.size() > budget)
                return {};
        }

        struct ChunkBuilder
        {
            bool hasSelf = false;
            std::vector<std::span<const std::byte>> players;
            std::vector<std::span<const std::byte>> npcs;
            std::vector<std::span<const std::byte>> combat;
            std::vector<std::span<const std::byte>> presentation;
            std::size_t usedBytes = 0;
        };

        auto varintLen = [](std::size_t n) noexcept -> std::size_t {
            std::size_t len = 1;
            while (n >= 0x80u)
            {
                n >>= 7u;
                ++len;
            }
            return len;
        };

        std::vector<ChunkBuilder> builders;
        auto startChunk = [&](bool includeSelf) -> ChunkBuilder& {
            builders.emplace_back();
            auto& b = builders.back();
            b.hasSelf = includeSelf;
            b.usedBytes = chunkHeaderFixed + (includeSelf ? encodedSelf.size() : 0);
            return b;
        };

        startChunk(!encodedSelf.empty());

        auto appendSection = [&](std::span<const std::span<const std::byte>> slices, auto memberPtr) -> bool {
            for (const auto slice : slices)
            {
                if (slice.empty() || chunkHeaderFixed + 2 + slice.size() > budget)
                    return false;
                auto& current = builders.back();
                auto& vec = current.*memberPtr;
                const std::size_t countOverhead = vec.empty()
                    ? varintLen(1)
                    : (varintLen(vec.size() + 1) - varintLen(vec.size()));
                if (current.usedBytes + countOverhead + slice.size() > budget)
                {
                    if (builders.size() >= MaximumCompactSnapshotChunks)
                        return false;
                    auto& next = startChunk(false);
                    auto& nextVec = next.*memberPtr;
                    nextVec.push_back(slice);
                    next.usedBytes += varintLen(1) + slice.size();
                }
                else
                {
                    vec.push_back(slice);
                    current.usedBytes += countOverhead + slice.size();
                }
            }
            return true;
        };

        if (!appendSection(playerSlices, &ChunkBuilder::players)
            || !appendSection(npcMotionSlices, &ChunkBuilder::npcs)
            || !appendSection(combatSlices, &ChunkBuilder::combat)
            || !appendSection(presentationSlices, &ChunkBuilder::presentation))
            return {};

        std::vector<std::vector<std::byte>> chunks;
        chunks.reserve(builders.size());
        const auto chunkCount = static_cast<std::uint8_t>(builders.size());
        for (std::size_t idx = 0; idx < builders.size(); ++idx)
        {
            const auto& b = builders[idx];
            Writer w;
            w.bytes.reserve(b.usedBytes);
            w.u8(CompactWireVersion);
            w.u8(static_cast<std::uint8_t>(idx));
            w.u8(chunkCount);
            const std::uint8_t flags = static_cast<std::uint8_t>((b.hasSelf ? 0x01u : 0u)
                | (!b.players.empty() ? 0x02u : 0u) | (!b.npcs.empty() ? 0x04u : 0u)
                | (!b.combat.empty() ? 0x08u : 0u) | (!b.presentation.empty() ? 0x10u : 0u));
            w.u8(flags);
            w.raw(tickRevPrefix.bytes);
            if (b.hasSelf)
                w.raw(encodedSelf);
            if (!b.players.empty())
            {
                w.varu(b.players.size());
                for (const auto s : b.players) w.raw(s);
            }
            if (!b.npcs.empty())
            {
                w.varu(b.npcs.size());
                for (const auto s : b.npcs) w.raw(s);
            }
            if (!b.combat.empty())
            {
                w.varu(b.combat.size());
                for (const auto s : b.combat) w.raw(s);
            }
            if (!b.presentation.empty())
            {
                w.varu(b.presentation.size());
                for (const auto s : b.presentation) w.raw(s);
            }
            if (w.bytes.size() > budget)
                return {};
            chunks.push_back(std::move(w.bytes));
        }
        return chunks;
    }

    std::vector<std::byte> encodeCompactWorldSnapshotChunk(const CompactWorldSnapshotChunk& value)
    {
        if (value.chunkCount == 0 || value.chunkCount > MaximumCompactSnapshotChunks
            || value.chunkIndex >= value.chunkCount)
            return {};
        Writer w;
        w.bytes.reserve(CompactSnapshotMaximumPayloadBytes);
        w.u8(CompactWireVersion);
        w.u8(value.chunkIndex);
        w.u8(value.chunkCount);
        const std::uint8_t flags = static_cast<std::uint8_t>((value.selfHeader.has_value() ? 0x01u : 0u)
            | (!value.players.empty() ? 0x02u : 0u) | (!value.npcMotions.empty() ? 0x04u : 0u)
            | (!value.combatDeltas.empty() ? 0x08u : 0u) | (!value.presentationDeltas.empty() ? 0x10u : 0u));
        w.u8(flags);
        w.varu(value.serverTick.value());
        w.varu(value.canonicalRevision.value());
        if (value.selfHeader)
            writeSelfHeader(w, *value.selfHeader, value.serverTick);
        if (!value.players.empty())
        {
            w.varu(value.players.size());
            for (const auto& p : value.players)
                writePlayerSpatial(w, p);
        }
        if (!value.npcMotions.empty())
        {
            w.varu(value.npcMotions.size());
            for (const auto& m : value.npcMotions)
                writeNpcMotion(w, m, value.serverTick);
        }
        if (!value.combatDeltas.empty())
        {
            w.varu(value.combatDeltas.size());
            for (const auto& c : value.combatDeltas)
                writeCombatVitals(w, c, value.serverTick);
        }
        if (!value.presentationDeltas.empty())
        {
            w.varu(value.presentationDeltas.size());
            for (const auto& pr : value.presentationDeltas)
                writePresentation(w, pr);
        }
        return w.bytes.size() <= CompactSnapshotMaximumPayloadBytes ? std::move(w.bytes) : std::vector<std::byte>{};
    }

    std::optional<CompactWorldSnapshotChunk> decodeCompactWorldSnapshotChunk(std::span<const std::byte> bytes)
    try
    {
        if (bytes.size() < 6 || bytes.size() > CompactSnapshotMaximumPayloadBytes)
            return std::nullopt;
        Reader r(bytes);
        if (r.u8() != CompactWireVersion)
            return std::nullopt;
        CompactWorldSnapshotChunk out;
        out.chunkIndex = r.u8();
        out.chunkCount = r.u8();
        const auto flags = r.u8();
        if (out.chunkCount == 0 || out.chunkCount > MaximumCompactSnapshotChunks
            || out.chunkIndex >= out.chunkCount || (flags & ~0x1fu) != 0)
            return std::nullopt;
        out.serverTick = r.strongVaru<ServerTick>();
        out.canonicalRevision = r.strongVaru<CanonicalRevision>();
        if ((flags & 0x01u) != 0)
            out.selfHeader = readSelfHeader(r, out.serverTick);
        if ((flags & 0x02u) != 0)
        {
            const auto n = r.count(MaximumSpatialWorldViewEntries);
            out.players.reserve(n);
            for (std::size_t i = 0; i < n; ++i)
                out.players.push_back(readPlayerSpatial(r));
        }
        if ((flags & 0x04u) != 0)
        {
            const auto n = r.count(MaximumEquipmentSnapshotActors);
            out.npcMotions.reserve(n);
            for (std::size_t i = 0; i < n; ++i)
                out.npcMotions.push_back(readNpcMotion(r, out.serverTick));
        }
        if ((flags & 0x08u) != 0)
        {
            const auto n = r.count(MaximumCombatSnapshotActors + MaximumCombatSnapshotPlayers);
            out.combatDeltas.reserve(n);
            for (std::size_t i = 0; i < n; ++i)
                out.combatDeltas.push_back(readCombatVitals(r, out.serverTick));
        }
        if ((flags & 0x10u) != 0)
        {
            const auto n = r.count(MaximumCombatSnapshotActors + MaximumCombatSnapshotPlayers + 1);
            out.presentationDeltas.reserve(n);
            for (std::size_t i = 0; i < n; ++i)
                out.presentationDeltas.push_back(readPresentation(r));
        }
        if (!r.empty())
            return std::nullopt;
        return out;
    }
    catch (...)
    {
        return std::nullopt;
    }
}
