#pragma once

/// @file ZoneDirectory.h
/// The map of a meshed world: which SimNode simulates which region of space. Zones are axis-aligned
/// boxes in Large World Coordinates (doubles; build them from cyskalyr::SectorCoord with fromSectors()), with
/// an inclusive minimum and an exclusive maximum so that adjacent zones never both contain a point.
///
/// The ReplicationLayer owns the directory and sends it to every SimNode whenever it changes
/// (static layout at start-up, splits and merges under load).

#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace cynodyr {

struct Zone {
    ZoneId id{kInvalidZone};
    cyskalyr::DAabb bounds{};
    NodeId node{kInvalidNode}; ///< The SimNode that simulates the zone.
    ZoneId parent{kInvalidZone}; ///< The zone it was split from, to which it can be merged back.

    friend bool operator==(const Zone &, const Zone &) = default;
};

class ZoneDirectory {
public:
    /// Bumped on every change: a node compares it to know whether its copy is current.
    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }
    [[nodiscard]] const std::vector<Zone> &zones() const noexcept { return zones_; }
    [[nodiscard]] bool empty() const noexcept { return zones_.empty(); }

    /// Adds a zone. @return its id, or InvalidArgument (empty box, null node) or AlreadyExists when
    /// it overlaps an existing zone.
    Result<ZoneId> addZone(const cyskalyr::DAabb &bounds, NodeId node, ZoneId parent = kInvalidZone);
    bool removeZone(ZoneId id);
    /// Hands the zone to another node.
    bool assign(ZoneId id, NodeId node);

    [[nodiscard]] const Zone *find(ZoneId id) const noexcept;
    [[nodiscard]] const Zone *zoneAt(const cyskalyr::DVec3 &position) const noexcept;
    /// The node that simulates `position`; kInvalidNode outside every zone.
    [[nodiscard]] NodeId nodeAt(const cyskalyr::DVec3 &position) const noexcept;
    [[nodiscard]] std::vector<ZoneId> zonesOf(NodeId node) const;
    [[nodiscard]] bool ownsAny(NodeId node) const noexcept;

    /// Appends the nodes, other than `exclude`, that simulate a zone within `margin` of `position`:
    /// the nodes that need a ghost of an entity standing there.
    void nodesNear(const cyskalyr::DVec3 &position, double margin, NodeId exclude, std::vector<NodeId> &out) const;
    /// Zones whose box is within `margin` of the box of `id`.
    [[nodiscard]] std::vector<ZoneId> neighbors(ZoneId id, double margin = 0.0) const;

    /// Cuts a zone in two along `axis` (0 = X, 1 = Y, 2 = Z) at `coordinate`. The lower part keeps
    /// the id and its node; the upper part becomes a new zone simulated by `newNode`, whose parent
    /// is the zone that was cut. @return the id of the new zone.
    Result<ZoneId> split(ZoneId id, int axis, double coordinate, NodeId newNode);
    /// Merges `absorbed` back into `kept`. The two boxes must form a box together.
    Status merge(ZoneId kept, ZoneId absorbed);

    void write(ByteWriter &out) const;
    /// Replaces the contents. @return false when the data is malformed (nothing is changed).
    [[nodiscard]] bool read(ByteReader &in);

    /// The box that covers the sectors [min, maxExclusive).
    [[nodiscard]] static cyskalyr::DAabb fromSectors(const cyskalyr::SectorCoord &min, const cyskalyr::SectorCoord &maxExclusive,
                                            double sectorSize = cyskalyr::kDefaultSectorSize) noexcept {
        return {cyskalyr::sectorOrigin(min, sectorSize), cyskalyr::sectorOrigin(maxExclusive, sectorSize)};
    }

private:
    [[nodiscard]] Zone *findMutable(ZoneId id) noexcept;
    std::vector<Zone> zones_;
    ZoneId nextId_{1};
    std::uint64_t version_{0};
};

} // namespace cynodyr
