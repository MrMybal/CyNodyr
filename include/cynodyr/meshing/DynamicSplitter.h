#pragma once

/// @file DynamicSplitter.h
/// Dynamic server meshing: watches the load every SimNode reports and decides when a zone must be
/// split onto a free node, and when two halves can be merged back.
///
///   Split  a node stays above its entity or tick-time threshold: its busiest zone is cut at the
///          median of its entities along the axis where they are most spread out, so that both
///          halves get the same population, and the upper half is given to an idle node.
///   Merge  the nodes of a zone and of the zone it was split from stay below the merge threshold
///          together: the child is merged back and its node returns to the idle pool.
///
/// The splitter only decides. The ReplicationLayer applies the decision to the ZoneDirectory; the
/// entities then standing in a zone their node no longer simulates migrate through the ordinary
/// AuthorityHandoff, a few per tick, without any client noticing.

#include <cynodyr/core/Types.h>
#include <cynodyr/meshing/ZoneDirectory.h>
#include <cynodyr/replication/NetEntity.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace cynodyr {

struct SplitConfig {
    bool enabled{false};
    std::size_t splitEntityThreshold{2000}; ///< Authoritative entities above which a node is overloaded.
    double splitTickTimeMs{0.0};            ///< Tick time above which a node is overloaded; 0 ignores it.
    std::size_t mergeEntityThreshold{600};  ///< Combined entities below which two halves are merged.
    TimeUs sustainUs{1'000'000};            ///< How long a condition must hold before acting on it.
    TimeUs cooldownUs{3'000'000};           ///< Minimum time between two changes of the directory.
    double minZoneExtent{5'000.0};         ///< Never produce a zone thinner than this (cm) along the cut.
};

struct NodeLoad {
    std::size_t entityCount{0};
    double tickTimeMs{0.0};
    TimeUs reportedUs{0};
};

struct SplitDecision {
    enum class Kind : std::uint8_t { None, Split, Merge };
    Kind kind{Kind::None};
    // Split: cut `zone` along `axis` at `coordinate`; the upper half goes to `targetNode`.
    // Merge: merge `absorbed` into `zone`.
    ZoneId zone{kInvalidZone};
    int axis{0};
    double coordinate{0.0};
    NodeId targetNode{kInvalidNode};
    ZoneId absorbed{kInvalidZone};
};

class DynamicSplitter {
public:
    explicit DynamicSplitter(const SplitConfig &config = {}) noexcept : config_(config) {}

    void reportLoad(NodeId node, const NodeLoad &load);
    void forgetNode(NodeId node);
    [[nodiscard]] const NodeLoad *loadOf(NodeId node) const;

    /// What to do now, if anything. `world` holds every entity with its authority node; `idleNodes`
    /// are the registered nodes that simulate no zone.
    [[nodiscard]] SplitDecision evaluate(TimeUs now, const ZoneDirectory &zones, const EntityWorld &world,
                                         std::span<const NodeId> idleNodes);

    /// The decision was applied to the directory: starts the cooldown.
    void applied(const SplitDecision &decision, TimeUs now);

    /// The balanced cut of `positions` inside `bounds`: the axis of greatest spread and the median
    /// coordinate on it. @return false when no cut leaves both halves at least `minExtent` thick.
    [[nodiscard]] static bool medianCut(const cyskalyr::DAabb &bounds, std::vector<cyskalyr::DVec3> &positions, double minExtent,
                                        int &axis, double &coordinate);

    [[nodiscard]] const SplitConfig &config() const noexcept { return config_; }
    void setConfig(const SplitConfig &config) noexcept { config_ = config; }

private:
    SplitConfig config_;
    std::unordered_map<NodeId, NodeLoad> loads_;
    std::unordered_map<NodeId, TimeUs> overloadedSince_;
    std::unordered_map<ZoneId, TimeUs> mergeableSince_;
    TimeUs lastChangeUs_{0};
    bool changed_{false};
};

} // namespace cynodyr
