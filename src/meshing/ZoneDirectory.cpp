#include <cynodyr/meshing/ZoneDirectory.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace cynodyr {

namespace {

constexpr std::size_t kMaxZones = 4096;

[[nodiscard]] bool validBox(const Aabb3d &b) noexcept {
    return std::isfinite(b.min.x) && std::isfinite(b.min.y) && std::isfinite(b.min.z) && std::isfinite(b.max.x) &&
           std::isfinite(b.max.y) && std::isfinite(b.max.z) && b.min.x < b.max.x && b.min.y < b.max.y &&
           b.min.z < b.max.z;
}

[[nodiscard]] double boxDistance(const Aabb3d &a, const Aabb3d &b) noexcept {
    const double dx = std::max({a.min.x - b.max.x, 0.0, b.min.x - a.max.x});
    const double dy = std::max({a.min.y - b.max.y, 0.0, b.min.y - a.max.y});
    const double dz = std::max({a.min.z - b.max.z, 0.0, b.min.z - a.max.z});
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

[[nodiscard]] double &component(Vec3d &v, int axis) noexcept { return axis == 0 ? v.x : (axis == 1 ? v.y : v.z); }
[[nodiscard]] double component(const Vec3d &v, int axis) noexcept { return axis == 0 ? v.x : (axis == 1 ? v.y : v.z); }

} // namespace

Zone *ZoneDirectory::findMutable(ZoneId id) noexcept {
    for (Zone &zone : zones_) {
        if (zone.id == id) {
            return &zone;
        }
    }
    return nullptr;
}

const Zone *ZoneDirectory::find(ZoneId id) const noexcept {
    for (const Zone &zone : zones_) {
        if (zone.id == id) {
            return &zone;
        }
    }
    return nullptr;
}

Result<ZoneId> ZoneDirectory::addZone(const Aabb3d &bounds, NodeId node, ZoneId parent) {
    if (!validBox(bounds) || node == kInvalidNode || zones_.size() >= kMaxZones) {
        return ErrorCode::InvalidArgument;
    }
    for (const Zone &zone : zones_) {
        if (zone.bounds.intersects(bounds)) {
            return ErrorCode::AlreadyExists;
        }
    }
    const ZoneId id = nextId_++;
    zones_.push_back({id, bounds, node, parent});
    ++version_;
    return id;
}

bool ZoneDirectory::removeZone(ZoneId id) {
    const auto it = std::find_if(zones_.begin(), zones_.end(), [&](const Zone &z) { return z.id == id; });
    if (it == zones_.end()) {
        return false;
    }
    zones_.erase(it);
    ++version_;
    return true;
}

bool ZoneDirectory::assign(ZoneId id, NodeId node) {
    Zone *zone = findMutable(id);
    if (zone == nullptr || node == kInvalidNode) {
        return false;
    }
    if (zone->node != node) {
        zone->node = node;
        ++version_;
    }
    return true;
}

const Zone *ZoneDirectory::zoneAt(const WorldPos &position) const noexcept {
    for (const Zone &zone : zones_) {
        if (zone.bounds.contains(position)) {
            return &zone;
        }
    }
    return nullptr;
}

NodeId ZoneDirectory::nodeAt(const WorldPos &position) const noexcept {
    const Zone *zone = zoneAt(position);
    return zone != nullptr ? zone->node : kInvalidNode;
}

std::vector<ZoneId> ZoneDirectory::zonesOf(NodeId node) const {
    std::vector<ZoneId> out;
    for (const Zone &zone : zones_) {
        if (zone.node == node) {
            out.push_back(zone.id);
        }
    }
    return out;
}

bool ZoneDirectory::ownsAny(NodeId node) const noexcept {
    for (const Zone &zone : zones_) {
        if (zone.node == node) {
            return true;
        }
    }
    return false;
}

void ZoneDirectory::nodesNear(const WorldPos &position, double margin, NodeId exclude, std::vector<NodeId> &out) const {
    for (const Zone &zone : zones_) {
        if (zone.node == exclude || zone.node == kInvalidNode || zone.bounds.distanceTo(position) > margin) {
            continue;
        }
        if (std::find(out.begin(), out.end(), zone.node) == out.end()) {
            out.push_back(zone.node);
        }
    }
}

std::vector<ZoneId> ZoneDirectory::neighbors(ZoneId id, double margin) const {
    std::vector<ZoneId> out;
    const Zone *self = find(id);
    if (self == nullptr) {
        return out;
    }
    for (const Zone &zone : zones_) {
        if (zone.id != id && boxDistance(self->bounds, zone.bounds) <= margin) {
            out.push_back(zone.id);
        }
    }
    return out;
}

Result<ZoneId> ZoneDirectory::split(ZoneId id, int axis, double coordinate, NodeId newNode) {
    Zone *zone = findMutable(id);
    if (zone == nullptr) {
        return ErrorCode::NotFound;
    }
    if (axis < 0 || axis > 2 || newNode == kInvalidNode || !std::isfinite(coordinate) ||
        coordinate <= component(zone->bounds.min, axis) || coordinate >= component(zone->bounds.max, axis) ||
        zones_.size() >= kMaxZones) {
        return ErrorCode::InvalidArgument;
    }
    Zone upper;
    upper.id = nextId_++;
    upper.bounds = zone->bounds;
    component(upper.bounds.min, axis) = coordinate;
    upper.node = newNode;
    upper.parent = id;
    component(zone->bounds.max, axis) = coordinate; // `zone` stays valid: nothing was inserted yet
    zones_.push_back(upper);
    ++version_;
    return upper.id;
}

Status ZoneDirectory::merge(ZoneId kept, ZoneId absorbed) {
    Zone *a = findMutable(kept);
    const Zone *b = find(absorbed);
    if (a == nullptr || b == nullptr || kept == absorbed) {
        return ErrorCode::NotFound;
    }
    // The union is a box only when the two share a full face: equal extents on two axes and
    // touching on the third.
    int touching = -1;
    for (int axis = 0; axis < 3; ++axis) {
        const bool sameExtent = component(a->bounds.min, axis) == component(b->bounds.min, axis) &&
                                component(a->bounds.max, axis) == component(b->bounds.max, axis);
        if (sameExtent) {
            continue;
        }
        const bool adjacent = component(a->bounds.max, axis) == component(b->bounds.min, axis) ||
                              component(b->bounds.max, axis) == component(a->bounds.min, axis);
        if (!adjacent || touching != -1) {
            return ErrorCode::InvalidArgument;
        }
        touching = axis;
    }
    if (touching == -1) {
        return ErrorCode::InvalidArgument;
    }
    component(a->bounds.min, touching) = std::min(component(a->bounds.min, touching), component(b->bounds.min, touching));
    component(a->bounds.max, touching) = std::max(component(a->bounds.max, touching), component(b->bounds.max, touching));
    for (Zone &zone : zones_) {
        if (zone.parent == absorbed) {
            zone.parent = kept;
        }
    }
    zones_.erase(std::find_if(zones_.begin(), zones_.end(), [&](const Zone &z) { return z.id == absorbed; }));
    ++version_;
    return {};
}

void ZoneDirectory::write(ByteWriter &out) const {
    out.u64(version_);
    out.u32(nextId_);
    out.varU(zones_.size());
    for (const Zone &zone : zones_) {
        out.u32(zone.id);
        out.u32(zone.node);
        out.u32(zone.parent);
        out.vec3d(zone.bounds.min);
        out.vec3d(zone.bounds.max);
    }
}

bool ZoneDirectory::read(ByteReader &in) {
    const std::uint64_t version = in.u64();
    const ZoneId nextId = in.u32();
    const std::uint64_t count = in.varUBounded(kMaxZones);
    std::vector<Zone> zones;
    zones.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count && in.ok(); ++i) {
        Zone zone;
        zone.id = in.u32();
        zone.node = in.u32();
        zone.parent = in.u32();
        zone.bounds.min = in.vec3d();
        zone.bounds.max = in.vec3d();
        if (!in.ok() || zone.id == kInvalidZone || zone.id >= nextId || !validBox(zone.bounds)) {
            return false;
        }
        zones.push_back(zone);
    }
    if (!in.ok()) {
        return false;
    }
    zones_ = std::move(zones);
    nextId_ = nextId;
    version_ = version;
    return true;
}

} // namespace cynodyr
