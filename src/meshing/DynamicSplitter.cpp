#include <cynodyr/meshing/DynamicSplitter.h>
#include "Trace.h"

#include <algorithm>
#include <utility>

namespace cynodyr {

namespace {
[[nodiscard]] double axisOf(const cyskalyr::DVec3 &v, int axis) noexcept { return axis == 0 ? v.x : (axis == 1 ? v.y : v.z); }
} // namespace

void DynamicSplitter::reportLoad(NodeId node, const NodeLoad &load) { loads_[node] = load; }

void DynamicSplitter::forgetNode(NodeId node) {
    loads_.erase(node);
    overloadedSince_.erase(node);
}

const NodeLoad *DynamicSplitter::loadOf(NodeId node) const {
    const auto it = loads_.find(node);
    return it == loads_.end() ? nullptr : &it->second;
}

bool DynamicSplitter::medianCut(const cyskalyr::DAabb &bounds, std::vector<cyskalyr::DVec3> &positions, double minExtent, int &axis,
                                double &coordinate) {
    if (positions.size() < 2) {
        return false;
    }
    // Axes by decreasing spread of the population: cutting across the widest spread separates it best.
    double spread[3];
    for (int a = 0; a < 3; ++a) {
        double lo = axisOf(positions.front(), a);
        double hi = lo;
        for (const cyskalyr::DVec3 &p : positions) {
            lo = std::min(lo, axisOf(p, a));
            hi = std::max(hi, axisOf(p, a));
        }
        spread[a] = hi - lo;
    }
    int order[3] = {0, 1, 2};
    std::sort(order, order + 3, [&](int a, int b) { return spread[a] > spread[b]; });
    for (const int candidate : order) {
        if (spread[candidate] <= 0.0) {
            break;
        }
        const std::size_t mid = positions.size() / 2;
        std::nth_element(positions.begin(), positions.begin() + static_cast<std::ptrdiff_t>(mid), positions.end(),
                         [&](const cyskalyr::DVec3 &a, const cyskalyr::DVec3 &b) { return axisOf(a, candidate) < axisOf(b, candidate); });
        const double upper = axisOf(positions[mid], candidate);
        double lower = axisOf(positions.front(), candidate);
        for (std::size_t i = 0; i < mid; ++i) {
            lower = std::max(lower, axisOf(positions[i], candidate));
        }
        // Between the two middle entities: half of them end up on each side.
        double cut = (lower + upper) * 0.5;
        const double lo = axisOf(bounds.lower, candidate) + minExtent;
        const double hi = axisOf(bounds.upper, candidate) - minExtent;
        if (lo > hi) {
            continue; // the zone is too thin along this axis
        }
        cut = std::clamp(cut, lo, hi);
        axis = candidate;
        coordinate = cut;
        return true;
    }
    return false;
}

SplitDecision DynamicSplitter::evaluate(TimeUs now, const ZoneDirectory &zones, const EntityWorld &world,
                                        std::span<const NodeId> idleNodes) {
    CYNODYR_SCOPE("DynamicSplitter::evaluate");
    SplitDecision decision;
    if (!config_.enabled) {
        return decision;
    }
    const bool cooling = changed_ && now - lastChangeUs_ < config_.cooldownUs;

    // Population per node, from the authoritative picture rather than from reports that lag.
    std::unordered_map<NodeId, std::size_t> population;
    for (const auto &[id, entity] : world.entities()) {
        ++population[entity.data.authority];
    }
    const auto populationOf = [&](NodeId node) {
        const auto it = population.find(node);
        return it == population.end() ? std::size_t{0} : it->second;
    };

    // --- Split -------------------------------------------------------------------------------------
    NodeId worst = kInvalidNode;
    std::size_t worstPopulation = 0;
    for (const auto &[node, load] : loads_) {
        const std::size_t count = populationOf(node);
        const bool overloaded = count > config_.splitEntityThreshold ||
                                (config_.splitTickTimeMs > 0.0 && load.tickTimeMs > config_.splitTickTimeMs);
        if (!overloaded || !zones.ownsAny(node)) {
            overloadedSince_.erase(node);
            continue;
        }
        const auto since = overloadedSince_.emplace(node, now).first->second;
        if (now - since >= config_.sustainUs && count >= worstPopulation) {
            worst = node;
            worstPopulation = count;
        }
    }
    if (worst != kInvalidNode && !cooling && !idleNodes.empty()) {
        // Its most populated zone.
        ZoneId busiest = kInvalidZone;
        std::vector<cyskalyr::DVec3> busiestPositions;
        for (const ZoneId zoneId : zones.zonesOf(worst)) {
            const Zone *zone = zones.find(zoneId);
            std::vector<cyskalyr::DVec3> positions;
            for (const auto &[id, entity] : world.entities()) {
                if (entity.data.authority == worst && cyskalyr::containsHalfOpen(zone->bounds, entity.data.state.position)) {
                    positions.push_back(entity.data.state.position);
                }
            }
            if (positions.size() > busiestPositions.size()) {
                busiest = zoneId;
                busiestPositions = std::move(positions);
            }
        }
        if (busiest != kInvalidZone) {
            int axis = 0;
            double coordinate = 0.0;
            if (medianCut(zones.find(busiest)->bounds, busiestPositions, config_.minZoneExtent, axis, coordinate)) {
                decision.kind = SplitDecision::Kind::Split;
                decision.zone = busiest;
                decision.axis = axis;
                decision.coordinate = coordinate;
                decision.targetNode = *std::min_element(idleNodes.begin(), idleNodes.end());
                return decision;
            }
        }
    }

    // --- Merge -------------------------------------------------------------------------------------
    for (const Zone &child : zones.zones()) {
        const Zone *parent = child.parent != kInvalidZone ? zones.find(child.parent) : nullptr;
        if (parent == nullptr || parent->node == child.node) {
            mergeableSince_.erase(child.id);
            continue;
        }
        // Only a node whose single zone is this child can be freed by the merge.
        const bool quiet = populationOf(parent->node) + populationOf(child.node) < config_.mergeEntityThreshold &&
                           zones.zonesOf(child.node).size() == 1;
        if (!quiet) {
            mergeableSince_.erase(child.id);
            continue;
        }
        const auto since = mergeableSince_.emplace(child.id, now).first->second;
        if (now - since >= config_.sustainUs && !cooling) {
            ZoneDirectory probe = zones; // the two must still form a box
            if (probe.merge(parent->id, child.id)) {
                decision.kind = SplitDecision::Kind::Merge;
                decision.zone = parent->id;
                decision.absorbed = child.id;
                decision.targetNode = child.node;
                return decision;
            }
        }
    }
    return decision;
}

void DynamicSplitter::applied(const SplitDecision &decision, TimeUs now) {
    if (decision.kind == SplitDecision::Kind::None) {
        return;
    }
    changed_ = true;
    lastChangeUs_ = now;
    overloadedSince_.clear();
    mergeableSince_.clear();
}

} // namespace cynodyr
