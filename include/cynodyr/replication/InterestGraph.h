#pragma once

/// @file InterestGraph.h
/// Spatial interest management in Large World Coordinates: which entities matter to an observer,
/// and how often each must be refreshed.
///
/// Entities live in a sparse grid keyed by 64-bit cell coordinates, so a world can span 10^4 km and
/// more without precision loss or dense storage. Distance bands map to update rates (60 Hz close to
/// the observer down to 1 Hz far away); relevance layers hide whole groups (teams, instances,
/// dimensions) from observers that do not share a layer bit.

#include <cynodyr/core/Types.h>
#include <cynodyr/replication/NetEntity.h>

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace cynodyr {

/// Entities closer than `maxDistance` (centimetres; and farther than the previous tier) refresh at
/// `hz`.
struct RateTier {
    double maxDistance{0.0};
    double hz{0.0};
};

struct InterestConfig {
    /// Ascending by distance. The last tier's distance is the relevance range.
    /// Defaults: 60 Hz up to 60 m, 30 Hz up to 200 m, 10 Hz up to 600 m, 4 Hz up to 1.5 km, 1 Hz up to 4 km.
    std::vector<RateTier> tiers{
        {6'000.0, 60.0}, {20'000.0, 30.0}, {60'000.0, 10.0}, {150'000.0, 4.0}, {400'000.0, 1.0}};
    /// Edge of a grid cell, in centimetres. 0 picks a quarter of the relevance range (hysteresis
    /// included), at least one metre.
    double cellSize{0.0};
    /// An entity already known to an observer stays relevant up to range * leaveHysteresis, so that
    /// one hovering at the edge does not flicker in and out.
    double leaveHysteresis{1.10};
};

struct Observer {
    cyskalyr::DVec3 position{};
    std::uint32_t layerMask{0xFFFFFFFFu};
    double rangeScale{1.0}; ///< Scales every tier distance (scopes, vehicles, spectators).
};

struct Relevance {
    NetEntityId id{};
    double distance{0.0};
    /// Refresh rate for this observer. 0 marks the hysteresis band: relevant only if already known.
    double hz{0.0};
};

class InterestGraph {
public:
    explicit InterestGraph(const InterestConfig &config = {});

    void upsert(NetEntityId id, const cyskalyr::DVec3 &position, std::uint32_t layerMask, bool alwaysRelevant);
    void remove(NetEntityId id);
    void clear();

    /// Makes the graph mirror `world`: inserts, moves and removes entries as needed.
    void syncFrom(const EntityWorld &world);

    /// Appends the entities relevant to `observer` to `out` (not cleared, unordered).
    void query(const Observer &observer, std::vector<Relevance> &out) const;

    /// Update rate at `distance`; 0 beyond the relevance range.
    [[nodiscard]] double rateAt(double distance, double rangeScale = 1.0) const noexcept;
    [[nodiscard]] double range() const noexcept { return range_; }
    [[nodiscard]] double maxRate() const noexcept { return maxRate_; }
    [[nodiscard]] double minRate() const noexcept { return minRate_; }
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] std::size_t cellCount() const noexcept { return cells_.size(); }
    [[nodiscard]] const InterestConfig &config() const noexcept { return config_; }

private:
    struct CellKey {
        std::int64_t x, y, z;
        friend bool operator==(const CellKey &, const CellKey &) = default;
    };
    struct CellHash {
        std::size_t operator()(const CellKey &k) const noexcept {
            std::uint64_t h = static_cast<std::uint64_t>(k.x) * 0x9E3779B185EBCA87ULL;
            h ^= static_cast<std::uint64_t>(k.y) * 0xC2B2AE3D27D4EB4FULL + (h << 6) + (h >> 2);
            h ^= static_cast<std::uint64_t>(k.z) * 0x165667B19E3779F9ULL + (h << 6) + (h >> 2);
            return static_cast<std::size_t>(h ^ (h >> 32));
        }
    };
    /// What a query reads, stored contiguously per cell: a query touches no other memory.
    struct CellItem {
        NetEntityId id;
        cyskalyr::DVec3 position;
        std::uint32_t layerMask;
    };
    struct Entry {
        cyskalyr::DVec3 position;
        std::uint32_t layerMask;
        bool always;
        CellKey cell;
        std::uint32_t slot; ///< Index of the entity in its cell.
        std::uint64_t stamp;
    };
    [[nodiscard]] CellKey cellOf(const cyskalyr::DVec3 &p) const noexcept;
    void addToCell(NetEntityId id, Entry &entry);
    void removeFromCell(const Entry &entry);
    void consider(NetEntityId id, const cyskalyr::DVec3 &position, std::uint32_t layerMask, bool always,
                  const Observer &observer, std::vector<Relevance> &out) const;

    InterestConfig config_;
    double cellSize_{100.0};
    double range_{0.0};
    double maxRate_{0.0};
    double minRate_{0.0};
    std::unordered_map<NetEntityId, Entry> entries_;
    std::unordered_map<CellKey, std::vector<CellItem>, CellHash> cells_;
    std::vector<NetEntityId> always_;
    std::uint64_t stamp_{0};
};

} // namespace cynodyr
