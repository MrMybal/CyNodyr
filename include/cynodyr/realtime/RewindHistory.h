#pragma once

/// @file RewindHistory.h
/// Lag compensation by server rewind. A client aims at what it sees: remote entities as they were
/// about (latency + interpolation delay) ago. The server keeps a short history of where every
/// hittable entity was, and evaluates a shot against the world as it was at the time the shooter
/// saw it, bounded so that a client cannot claim an arbitrarily old world.
///
/// Positions are double3; times are in the unit the caller records with (CyNodyr uses server ticks).

#include <cynodyr/core/Types.h>

#include <cstddef>
#include <deque>
#include <optional>
#include <unordered_map>

namespace cynodyr {

struct RewindConfig {
    double maxRewind{30.0};             ///< Deepest rewind granted, in time units (30 ticks = 500 ms at 60 Hz).
    std::size_t capacityPerEntity{128}; ///< Samples kept per entity.
};

struct RayHit {
    NetEntityId entity{};
    double distance{0.0};      ///< Along the ray, from its origin to the entry point.
    cyskalyr::DVec3 point{};          ///< Entry point on the entity's bounding sphere.
    cyskalyr::DVec3 entityPosition{}; ///< Where the entity was at the evaluated time.
};

class RewindHistory {
public:
    explicit RewindHistory(const RewindConfig &config = {}) noexcept : config_(config) {}

    /// Records where `entity` is at `time`, with the radius of its bounding sphere. Times increase.
    void record(double time, NetEntityId entity, const cyskalyr::DVec3 &position, double radius);
    void forget(NetEntityId entity);
    /// Drops the samples no rewind can reach any more.
    void prune(double now);

    /// The time a shot claiming `requestedTime` is evaluated at: never in the future, never older
    /// than `maxRewind` before `now`.
    [[nodiscard]] double clampTime(double requestedTime, double now) const noexcept;

    /// Position of `entity` at `time`, interpolated between the two samples around it and clamped
    /// to the recorded span. Empty when nothing is recorded for it.
    [[nodiscard]] std::optional<cyskalyr::DVec3> positionAt(NetEntityId entity, double time) const;

    /// Closest entity hit by the ray, with every entity where it was at `time`.
    /// @param direction Need not be normalised; a null direction hits nothing.
    [[nodiscard]] std::optional<RayHit> raycast(const cyskalyr::DVec3 &origin, const cyskalyr::DVec3 &direction, double maxDistance,
                                                double time, NetEntityId ignore = {}) const;

    [[nodiscard]] std::size_t entityCount() const noexcept { return tracks_.size(); }

private:
    struct Sample {
        double time;
        cyskalyr::DVec3 position;
        double radius;
    };
    [[nodiscard]] static bool sampleAt(const std::deque<Sample> &track, double time, cyskalyr::DVec3 &position,
                                       double &radius);

    RewindConfig config_;
    std::unordered_map<NetEntityId, std::deque<Sample>> tracks_;
};

} // namespace cynodyr
