#include <cynodyr/meshing/ZoneDirectory.h>

#include <algorithm>
#include <utility>

namespace cynodyr {

namespace {

constexpr std::size_t kMaxZones = 4096;

/// Finite and not flat on any axis: the zones tile space, so every zone has a volume.
[[nodiscard]] bool validBox(const cyskalyr::DAabb &b) noexcept {
    return cyskalyr::isFinite(b.lower) && cyskalyr::isFinite(b.upper) && b.lower.x < b.upper.x &&
           b.lower.y < b.upper.y && b.lower.z < b.upper.z;
}

[[nodiscard]] double &component(cyskalyr::DVec3 &v, int axis) noexcept { return v[static_cast<std::size_t>(axis)]; }
[[nodiscard]] double component(const cyskalyr::DVec3 &v, int axis) noexcept { return v[static_cast<std::size_t>(axis)]; }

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

Result<ZoneId> ZoneDirectory::addZone(const cyskalyr::DAabb &bounds, NodeId node, ZoneId parent) {
    if (!validBox(bounds) || node == kInvalidNode || zones_.size() >= kMaxZones) {
        return ErrorCode::InvalidArgument;
    }
    for (const Zone &zone : zones_) {
        if (cyskalyr::overlapsInterior(zone.bounds, bounds)) {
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

const Zone *ZoneDirectory::zoneAt(const cyskalyr::DVec3 &position) const noexcept {
    for (const Zone &zone : zones_) {
        if (cyskalyr::containsHalfOpen(zone.bounds, position)) {
            return &zone;
        }
    }
    return nullptr;
}

NodeId ZoneDirectory::nodeAt(const cyskalyr::DVec3 &position) const noexcept {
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

void ZoneDirectory::nodesNear(const cyskalyr::DVec3 &position, double margin, NodeId exclude, std::vector<NodeId> &out) const {
    for (const Zone &zone : zones_) {
        if (zone.node == exclude || zone.node == kInvalidNode || cyskalyr::sqrt(cyskalyr::distanceSquared(zone.bounds, position)) > margin) {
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
        if (zone.id != id && cyskalyr::sqrt(cyskalyr::distanceSquared(self->bounds, zone.bounds)) <= margin) {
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
    if (axis < 0 || axis > 2 || newNode == kInvalidNode || !cyskalyr::isFinite(coordinate) ||
        coordinate <= component(zone->bounds.lower, axis) || coordinate >= component(zone->bounds.upper, axis) ||
        zones_.size() >= kMaxZones) {
        return ErrorCode::InvalidArgument;
    }
    Zone upper;
    upper.id = nextId_++;
    upper.bounds = zone->bounds;
    component(upper.bounds.lower, axis) = coordinate;
    upper.node = newNode;
    upper.parent = id;
    component(zone->bounds.upper, axis) = coordinate; // `zone` stays valid: nothing was inserted yet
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
        const bool sameExtent = component(a->bounds.lower, axis) == component(b->bounds.lower, axis) &&
                                component(a->bounds.upper, axis) == component(b->bounds.upper, axis);
        if (sameExtent) {
            continue;
        }
        const bool adjacent = component(a->bounds.upper, axis) == component(b->bounds.lower, axis) ||
                              component(b->bounds.upper, axis) == component(a->bounds.lower, axis);
        if (!adjacent || touching != -1) {
            return ErrorCode::InvalidArgument;
        }
        touching = axis;
    }
    if (touching == -1) {
        return ErrorCode::InvalidArgument;
    }
    component(a->bounds.lower, touching) = std::min(component(a->bounds.lower, touching), component(b->bounds.lower, touching));
    component(a->bounds.upper, touching) = std::max(component(a->bounds.upper, touching), component(b->bounds.upper, touching));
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
        out.vec3d(zone.bounds.lower);
        out.vec3d(zone.bounds.upper);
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
        zone.bounds.lower = in.vec3d();
        zone.bounds.upper = in.vec3d();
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
