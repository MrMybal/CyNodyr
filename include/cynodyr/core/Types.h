#pragma once

/// @file Types.h
/// Vocabulary types of CyNodyr: identities and ticks. Positions, rotations, boxes and sectors are
/// CySkalyr's (cyskalyr::DVec3, Quat, Vec3, DAabb, SectorCoord), in its convention: +X forward, +Y
/// right, +Z up, left-handed, 1 unit = 1 cm, world positions in f64.

#include <CyTransport/Types.hpp>

#include <cyskalyr/geom/Aabb.h>
#include <cyskalyr/linear/Quat.h>
#include <cyskalyr/linear/Vec3.h>
#include <cyskalyr/lwc/Sectors.h>

#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace cynodyr {

/// Cryptographic identity of a transport peer (owned by CyTransport).
using PeerId = cytransport::PeerId;

/// Simulation step counter. At 60 Hz it wraps after more than two years.
using Tick = std::uint32_t;

/// Monotonic time in microseconds (see monotonicNowUs()).
using TimeUs = std::int64_t;

/// Session-wide identity of a participant: dedicated server, SimNode, replication layer, client or
/// P2P peer. Assigned by the session authority; 0 is never a valid node. Only nodes whose id fits in
/// 16 bits may allocate entity ids.
using NodeId = std::uint32_t;
using ZoneId = std::uint32_t;
using TypeId = std::uint32_t;
using RpcId = std::uint32_t;

inline constexpr NodeId kInvalidNode = 0;
inline constexpr ZoneId kInvalidZone = 0;

/// Now, on the monotonic clock every CyNodyr component uses.
[[nodiscard]] inline TimeUs monotonicNowUs() noexcept {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// 64-bit network identity of an entity, unique in a session without coordination: the low 16 bits
/// name the node that allocated it, the upper 48 bits are that node's serial counter. Small serials
/// keep the varint form short on the wire.
struct NetEntityId {
    std::uint64_t value{0};

    [[nodiscard]] static constexpr NetEntityId make(NodeId allocator, std::uint64_t serial) noexcept {
        return NetEntityId{(serial << 16) | (static_cast<std::uint64_t>(allocator) & 0xFFFFu)};
    }
    [[nodiscard]] constexpr bool valid() const noexcept { return value != 0; }
    [[nodiscard]] constexpr NodeId allocator() const noexcept { return static_cast<NodeId>(value & 0xFFFFu); }
    [[nodiscard]] constexpr std::uint64_t serial() const noexcept { return value >> 16; }

    friend constexpr auto operator<=>(const NetEntityId &, const NetEntityId &) = default;
};

} // namespace cynodyr

template <>
struct std::hash<cynodyr::NetEntityId> {
    [[nodiscard]] std::size_t operator()(const cynodyr::NetEntityId &id) const noexcept {
        std::uint64_t v = id.value;
        v ^= v >> 33;
        v *= 0xff51afd7ed558ccdULL;
        v ^= v >> 33;
        return static_cast<std::size_t>(v);
    }
};
