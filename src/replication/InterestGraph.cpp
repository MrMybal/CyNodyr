#include <cynodyr/replication/InterestGraph.h>
#include "Trace.h"

#include <cyskalyr/core/Math.h>
#include <cyskalyr/core/Scalar.h>

#include <algorithm>

namespace cynodyr {

InterestGraph::InterestGraph(const InterestConfig &config) : config_(config) {
    std::sort(config_.tiers.begin(), config_.tiers.end(),
              [](const RateTier &a, const RateTier &b) { return a.maxDistance < b.maxDistance; });
    if (config_.tiers.empty()) {
        config_.tiers.push_back({100'000.0, 30.0}); // 1 km
    }
    if (config_.leaveHysteresis < 1.0) {
        config_.leaveHysteresis = 1.0;
    }
    range_ = config_.tiers.back().maxDistance;
    maxRate_ = 0.0;
    minRate_ = config_.tiers.front().hz;
    for (const RateTier &tier : config_.tiers) {
        maxRate_ = std::max(maxRate_, tier.hz);
        minRate_ = std::min(minRate_, tier.hz);
    }
    cellSize_ = config_.cellSize > 0.0 ? config_.cellSize : std::max(100.0, range_ * config_.leaveHysteresis / 4.0);
}

InterestGraph::CellKey InterestGraph::cellOf(const cyskalyr::DVec3 &p) const noexcept {
    // Saturated at the ends of the i64 range, 0 for NaN: defined for every position.
    return {cyskalyr::floorToI64(p.x / cellSize_), cyskalyr::floorToI64(p.y / cellSize_),
            cyskalyr::floorToI64(p.z / cellSize_)};
}

void InterestGraph::addToCell(NetEntityId id, Entry &entry) {
    auto &items = cells_[entry.cell];
    entry.slot = static_cast<std::uint32_t>(items.size());
    items.push_back({id, entry.position, entry.layerMask});
}

void InterestGraph::removeFromCell(const Entry &entry) {
    const auto it = cells_.find(entry.cell);
    if (it == cells_.end() || entry.slot >= it->second.size()) {
        return;
    }
    auto &items = it->second;
    if (entry.slot + 1 != items.size()) {
        // The last item takes the freed slot, and its entry follows it.
        items[entry.slot] = items.back();
        const auto moved = entries_.find(items[entry.slot].id);
        if (moved != entries_.end()) {
            moved->second.slot = entry.slot;
        }
    }
    items.pop_back();
    if (items.empty()) {
        cells_.erase(it);
    }
}

void InterestGraph::upsert(NetEntityId id, const cyskalyr::DVec3 &position, std::uint32_t layerMask, bool alwaysRelevant) {
    const CellKey cell = cellOf(position);
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
        Entry &entry = entries_.emplace(id, Entry{position, layerMask, alwaysRelevant, cell, 0, stamp_}).first->second;
        if (alwaysRelevant) {
            always_.push_back(id);
        } else {
            addToCell(id, entry);
        }
        return;
    }
    Entry &entry = it->second;
    entry.stamp = stamp_;
    const bool sameCell = entry.cell == cell;
    if (entry.always == alwaysRelevant && sameCell && entry.position == position && entry.layerMask == layerMask) {
        return; // nothing moved: the common case of a sync
    }
    if (!entry.always) {
        if (!alwaysRelevant && sameCell) {
            // Moved inside its cell: refresh the copy the queries read.
            CellItem &item = cells_[cell][entry.slot];
            item.position = position;
            item.layerMask = layerMask;
            entry.position = position;
            entry.layerMask = layerMask;
            return;
        }
        removeFromCell(entry);
    } else if (!alwaysRelevant) {
        always_.erase(std::remove(always_.begin(), always_.end(), id), always_.end());
    }
    entry.position = position;
    entry.layerMask = layerMask;
    entry.cell = cell;
    if (alwaysRelevant) {
        if (!entry.always) {
            always_.push_back(id);
        }
    } else {
        addToCell(id, entry);
    }
    entry.always = alwaysRelevant;
}

void InterestGraph::remove(NetEntityId id) {
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
        return;
    }
    if (it->second.always) {
        always_.erase(std::remove(always_.begin(), always_.end(), id), always_.end());
    } else {
        removeFromCell(it->second);
    }
    entries_.erase(it);
}

void InterestGraph::clear() {
    entries_.clear();
    cells_.clear();
    always_.clear();
}

void InterestGraph::syncFrom(const EntityWorld &world) {
    CYNODYR_SCOPE("InterestGraph::syncFrom");
    ++stamp_;
    for (const auto &[id, entity] : world.entities()) {
        upsert(id, entity.data.state.position, entity.data.layerMask,
               (entity.data.flags & EntityFlags::AlwaysRelevant) != 0);
    }
    if (entries_.size() != world.size()) {
        std::vector<NetEntityId> gone;
        for (const auto &[id, entry] : entries_) {
            if (entry.stamp != stamp_) {
                gone.push_back(id);
            }
        }
        for (const NetEntityId id : gone) {
            remove(id);
        }
    }
}

double InterestGraph::rateAt(double distance, double rangeScale) const noexcept {
    for (const RateTier &tier : config_.tiers) {
        if (distance <= tier.maxDistance * rangeScale) {
            return tier.hz;
        }
    }
    return 0.0;
}

void InterestGraph::consider(NetEntityId id, const cyskalyr::DVec3 &position, std::uint32_t layerMask, bool always,
                             const Observer &observer, std::vector<Relevance> &out) const {
    if ((layerMask & observer.layerMask) == 0) {
        return;
    }
    const double reach = range_ * observer.rangeScale;
    const double outer = reach * config_.leaveHysteresis;
    const double dSq = lengthSquared(position - observer.position);
    if (always) {
        const double d = cyskalyr::sqrt(dSq);
        const double hz = rateAt(d, observer.rangeScale);
        out.push_back({id, d, hz > 0.0 ? hz : minRate_});
        return;
    }
    if (dSq > outer * outer) {
        return; // the common rejection, without a square root
    }
    const double d = cyskalyr::sqrt(dSq);
    out.push_back({id, d, d <= reach ? rateAt(d, observer.rangeScale) : 0.0});
}

void InterestGraph::query(const Observer &observer, std::vector<Relevance> &out) const {
    CYNODYR_SCOPE("InterestGraph::query");
    for (const NetEntityId id : always_) {
        const auto it = entries_.find(id);
        if (it != entries_.end()) {
            consider(id, it->second.position, it->second.layerMask, true, observer, out);
        }
    }
    if (observer.rangeScale <= 0.0) {
        return; // no viewpoint: nothing spatial is relevant, not even what stands exactly there
    }
    const double reach = range_ * observer.rangeScale * config_.leaveHysteresis;
    const cyskalyr::DVec3 &p = observer.position;
    const CellKey lo = cellOf({p.x - reach, p.y - reach, p.z - reach});
    const CellKey hi = cellOf({p.x + reach, p.y + reach, p.z + reach});
    const double spanCells = static_cast<double>(hi.x - lo.x + 1) * static_cast<double>(hi.y - lo.y + 1) *
                             static_cast<double>(hi.z - lo.z + 1);
    const auto visit = [&](const std::vector<CellItem> &items) {
        for (const CellItem &item : items) {
            consider(item.id, item.position, item.layerMask, false, observer, out);
        }
    };
    if (spanCells > static_cast<double>(cells_.size())) {
        // Fewer occupied cells than cells in range: walk the occupied ones.
        for (const auto &[cell, items] : cells_) {
            if (cell.x >= lo.x && cell.x <= hi.x && cell.y >= lo.y && cell.y <= hi.y && cell.z >= lo.z &&
                cell.z <= hi.z) {
                visit(items);
            }
        }
        return;
    }
    for (std::int64_t x = lo.x; x <= hi.x; ++x) {
        for (std::int64_t y = lo.y; y <= hi.y; ++y) {
            for (std::int64_t z = lo.z; z <= hi.z; ++z) {
                const auto it = cells_.find(CellKey{x, y, z});
                if (it != cells_.end()) {
                    visit(it->second);
                }
            }
        }
    }
}

} // namespace cynodyr
