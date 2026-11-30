#pragma once

/// @file Types.h
/// Vocabulary types of CyNodyr: identities, ticks, Large World Coordinates (double3 + SectorCoord)
/// and axis-aligned boxes. Value types only, no dependency beyond the standard library and the
/// CyTransport contract.

#include <CyTransport/Types.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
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

// ---------------------------------------------------------------------------------------------------
// Large World Coordinates
// ---------------------------------------------------------------------------------------------------

/// double3: absolute world position or displacement, exact to the micrometre at 10^7 m.
struct Vec3d {
    double x{0.0};
    double y{0.0};
    double z{0.0};

    friend constexpr bool operator==(const Vec3d &, const Vec3d &) = default;
    constexpr Vec3d &operator+=(const Vec3d &o) noexcept {
        x += o.x;
        y += o.y;
        z += o.z;
        return *this;
    }
    constexpr Vec3d &operator-=(const Vec3d &o) noexcept {
        x -= o.x;
        y -= o.y;
        z -= o.z;
        return *this;
    }
};
[[nodiscard]] constexpr Vec3d operator+(Vec3d a, const Vec3d &b) noexcept { return a += b; }
[[nodiscard]] constexpr Vec3d operator-(Vec3d a, const Vec3d &b) noexcept { return a -= b; }
[[nodiscard]] constexpr Vec3d operator*(const Vec3d &a, double s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
[[nodiscard]] constexpr double dot(const Vec3d &a, const Vec3d &b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
[[nodiscard]] constexpr double lengthSquared(const Vec3d &a) noexcept { return dot(a, a); }
[[nodiscard]] inline double length(const Vec3d &a) noexcept { return std::sqrt(lengthSquared(a)); }
[[nodiscard]] inline double distance(const Vec3d &a, const Vec3d &b) noexcept { return length(a - b); }
[[nodiscard]] constexpr Vec3d lerp(const Vec3d &a, const Vec3d &b, double t) noexcept {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}

using WorldPos = Vec3d;

struct Vec3f {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    friend constexpr bool operator==(const Vec3f &, const Vec3f &) = default;
};

/// Unit quaternion (x, y, z, w). Default: identity.
struct Quat {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    float w{1.0f};
    friend constexpr bool operator==(const Quat &, const Quat &) = default;
};

/// Normalised linear interpolation along the shortest arc.
[[nodiscard]] inline Quat nlerp(const Quat &a, const Quat &b, float t) noexcept {
    const float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    const float s = d < 0.0f ? -1.0f : 1.0f;
    Quat q{a.x + (s * b.x - a.x) * t, a.y + (s * b.y - a.y) * t, a.z + (s * b.z - a.z) * t,
           a.w + (s * b.w - a.w) * t};
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n <= 1e-12f) {
        return a;
    }
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

/// Integer coordinates of a cubic world sector. With local float offsets it is the form renderers
/// and physics engines consume (camera-relative rendering, per-sector simulation islands).
struct SectorCoord {
    std::int32_t x{0};
    std::int32_t y{0};
    std::int32_t z{0};
    friend constexpr auto operator<=>(const SectorCoord &, const SectorCoord &) = default;
};

inline constexpr double kDefaultSectorSize = 1024.0;

[[nodiscard]] inline SectorCoord sectorOf(const WorldPos &p, double sectorSize = kDefaultSectorSize) noexcept {
    return {static_cast<std::int32_t>(std::floor(p.x / sectorSize)),
            static_cast<std::int32_t>(std::floor(p.y / sectorSize)),
            static_cast<std::int32_t>(std::floor(p.z / sectorSize))};
}
[[nodiscard]] constexpr WorldPos sectorOrigin(const SectorCoord &s, double sectorSize = kDefaultSectorSize) noexcept {
    return {s.x * sectorSize, s.y * sectorSize, s.z * sectorSize};
}
/// Offset of `p` inside its sector, as floats: precise because it stays below `sectorSize`.
[[nodiscard]] inline Vec3f localInSector(const WorldPos &p, double sectorSize = kDefaultSectorSize) noexcept {
    const WorldPos o = sectorOrigin(sectorOf(p, sectorSize), sectorSize);
    return {static_cast<float>(p.x - o.x), static_cast<float>(p.y - o.y), static_cast<float>(p.z - o.z)};
}
[[nodiscard]] constexpr WorldPos worldFromSector(const SectorCoord &s, const Vec3f &local,
                                                 double sectorSize = kDefaultSectorSize) noexcept {
    const WorldPos o = sectorOrigin(s, sectorSize);
    return {o.x + local.x, o.y + local.y, o.z + local.z};
}

/// Axis-aligned box in world coordinates. `min` is inclusive and `max` exclusive, so adjacent zones
/// that share a face never both contain a point.
struct Aabb3d {
    Vec3d min{};
    Vec3d max{};

    friend constexpr bool operator==(const Aabb3d &, const Aabb3d &) = default;

    [[nodiscard]] constexpr bool contains(const Vec3d &p) const noexcept {
        return p.x >= min.x && p.x < max.x && p.y >= min.y && p.y < max.y && p.z >= min.z && p.z < max.z;
    }
    [[nodiscard]] constexpr Vec3d center() const noexcept {
        return {(min.x + max.x) * 0.5, (min.y + max.y) * 0.5, (min.z + max.z) * 0.5};
    }
    [[nodiscard]] constexpr Vec3d size() const noexcept { return max - min; }
    [[nodiscard]] constexpr Aabb3d expanded(double margin) const noexcept {
        return {{min.x - margin, min.y - margin, min.z - margin}, {max.x + margin, max.y + margin, max.z + margin}};
    }
    [[nodiscard]] constexpr bool intersects(const Aabb3d &o) const noexcept {
        return min.x < o.max.x && o.min.x < max.x && min.y < o.max.y && o.min.y < max.y && min.z < o.max.z &&
               o.min.z < max.z;
    }
    /// Distance from `p` to the box; 0 when `p` is inside.
    [[nodiscard]] inline double distanceTo(const Vec3d &p) const noexcept {
        const double dx = std::max({min.x - p.x, 0.0, p.x - max.x});
        const double dy = std::max({min.y - p.y, 0.0, p.y - max.y});
        const double dz = std::max({min.z - p.z, 0.0, p.z - max.z});
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }
    /// How deep `p` is inside the box: distance to the nearest face, negative when outside.
    [[nodiscard]] inline double depthInside(const Vec3d &p) const noexcept {
        return std::min({p.x - min.x, max.x - p.x, p.y - min.y, max.y - p.y, p.z - min.z, max.z - p.z});
    }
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
