#pragma once

/// @file GhostManager.h
/// Ghost entities: read-only copies of an entity on the SimNodes whose zone it approaches.
///
/// An entity is simulated by one node only. When it comes within `margin` of a zone simulated by
/// another node, that node receives a ghost of it, refreshed every tick: its players see the
/// entity arrive, can aim at it and interact with it (through a CrossNodeRpc to the authority)
/// before it crosses, and the handoff that follows only has to promote a copy that is already
/// there.
///
/// GhostManager decides which nodes hold a ghost of which entity. It runs in the ReplicationLayer,
/// which knows every entity and the whole ZoneDirectory.

#include <cynodyr/core/Types.h>
#include <cynodyr/meshing/ZoneDirectory.h>

#include <cstddef>
#include <unordered_map>
#include <vector>

namespace cynodyr {

struct GhostConfig {
    double margin{20'000.0};        ///< A ghost is created when the entity is this close (cm) to a foreign zone.
    double releaseMargin{25'000.0}; ///< And removed when it is farther than this: no flicker at the edge.
};

struct GhostChange {
    NetEntityId entity{};
    NodeId node{kInvalidNode};
    bool added{false}; ///< true: `node` must receive a ghost; false: it must drop it.
};

class GhostManager {
public:
    explicit GhostManager(const GhostConfig &config = {}) noexcept;

    /// Re-evaluates one entity and appends what changed. The authority never holds a ghost of its
    /// own entity: a node that becomes the authority leaves the set (reported as removed).
    void update(NetEntityId entity, const cyskalyr::DVec3 &position, NodeId authority, const ZoneDirectory &zones,
                std::vector<GhostChange> &changes);

    /// The entity is gone: every node holding a ghost must drop it.
    void remove(NetEntityId entity, std::vector<GhostChange> &changes);
    /// A node left the mesh: it holds nothing any more (no change is reported for it).
    void forgetNode(NodeId node);

    [[nodiscard]] bool holds(NetEntityId entity, NodeId node) const;
    /// The nodes that hold a ghost of `entity` (empty when none).
    [[nodiscard]] const std::vector<NodeId> &holdersOf(NetEntityId entity) const;
    [[nodiscard]] std::size_t ghostCount() const noexcept { return count_; }
    [[nodiscard]] const GhostConfig &config() const noexcept { return config_; }

private:
    GhostConfig config_;
    std::unordered_map<NetEntityId, std::vector<NodeId>> holders_;
    std::size_t count_{0};
    std::vector<NodeId> scratchNear_;
    std::vector<NodeId> scratchKeep_;
};

} // namespace cynodyr
