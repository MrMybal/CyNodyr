#include <cynodyr/meshing/GhostManager.h>

#include <algorithm>

namespace cynodyr {

namespace {
const std::vector<NodeId> &noHolders() {
    static const std::vector<NodeId> empty;
    return empty;
}
} // namespace

GhostManager::GhostManager(const GhostConfig &config) noexcept : config_(config) {
    if (config_.releaseMargin < config_.margin) {
        config_.releaseMargin = config_.margin;
    }
}

void GhostManager::update(NetEntityId entity, const cyskalyr::DVec3 &position, NodeId authority, const ZoneDirectory &zones,
                          std::vector<GhostChange> &changes) {
    scratchNear_.clear();
    scratchKeep_.clear();
    zones.nodesNear(position, config_.margin, authority, scratchNear_);
    zones.nodesNear(position, config_.releaseMargin, authority, scratchKeep_);

    auto it = holders_.find(entity);
    if (it == holders_.end()) {
        if (scratchNear_.empty()) {
            return;
        }
        it = holders_.emplace(entity, std::vector<NodeId>{}).first;
    }
    std::vector<NodeId> &holders = it->second;
    // Drop the holders that are too far now, or that became the authority.
    for (std::size_t i = 0; i < holders.size();) {
        const NodeId node = holders[i];
        if (std::find(scratchKeep_.begin(), scratchKeep_.end(), node) == scratchKeep_.end()) {
            changes.push_back({entity, node, false});
            holders[i] = holders.back();
            holders.pop_back();
            --count_;
        } else {
            ++i;
        }
    }
    for (const NodeId node : scratchNear_) {
        if (std::find(holders.begin(), holders.end(), node) == holders.end()) {
            holders.push_back(node);
            changes.push_back({entity, node, true});
            ++count_;
        }
    }
    if (holders.empty()) {
        holders_.erase(it);
    }
}

void GhostManager::remove(NetEntityId entity, std::vector<GhostChange> &changes) {
    const auto it = holders_.find(entity);
    if (it == holders_.end()) {
        return;
    }
    for (const NodeId node : it->second) {
        changes.push_back({entity, node, false});
    }
    count_ -= it->second.size();
    holders_.erase(it);
}

void GhostManager::forgetNode(NodeId node) {
    for (auto it = holders_.begin(); it != holders_.end();) {
        auto &holders = it->second;
        const auto found = std::find(holders.begin(), holders.end(), node);
        if (found != holders.end()) {
            holders.erase(found);
            --count_;
        }
        it = holders.empty() ? holders_.erase(it) : std::next(it);
    }
}

bool GhostManager::holds(NetEntityId entity, NodeId node) const {
    const auto it = holders_.find(entity);
    return it != holders_.end() && std::find(it->second.begin(), it->second.end(), node) != it->second.end();
}

const std::vector<NodeId> &GhostManager::holdersOf(NetEntityId entity) const {
    const auto it = holders_.find(entity);
    return it == holders_.end() ? noHolders() : it->second;
}

} // namespace cynodyr
