#pragma once

/// @file InterpolationBuffer.h
/// Smooth display of remote entities. Snapshots arrive irregularly (loss, jitter, adaptive rates);
/// the client renders each remote entity slightly in the past, interpolating between the two
/// snapshots around the render time, and extrapolates along the velocity for a bounded time when a
/// snapshot is late.
///
/// Positions stay double3 from the wire to the sample: interpolation is exact to the micrometre at
/// 10^4 km. Times are in any monotonic unit; CyNodyr uses server ticks.

#include <cynodyr/core/Types.h>

#include <cstddef>
#include <deque>

namespace cynodyr {

struct InterpolationConfig {
    std::size_t capacity{64};       ///< Samples kept.
    double maxExtrapolation{6.0};   ///< Longest extrapolation past the newest sample, in time units.
    double secondsPerUnit{1.0 / 60.0}; ///< Converts time units to seconds for the velocity.
};

struct TransformSample {
    double time{0.0};
    cyskalyr::DVec3 position{};
    cyskalyr::Quat rotation{};
    cyskalyr::Vec3 velocity{};
};

struct InterpolatedTransform {
    bool valid{false};        ///< False when the buffer is empty.
    bool extrapolated{false}; ///< True when `time` was past the newest sample.
    bool clamped{false};      ///< True when the extrapolation limit, or the oldest sample, was hit.
    cyskalyr::DVec3 position{};
    cyskalyr::Quat rotation{};
    cyskalyr::Vec3 velocity{};
};

class InterpolationBuffer {
public:
    explicit InterpolationBuffer(const InterpolationConfig &config = {}) noexcept : config_(config) {}

    /// Adds a snapshot. Out-of-order samples are inserted in place; one with an existing time
    /// replaces it.
    void push(const TransformSample &sample);

    /// The transform at `time`.
    [[nodiscard]] InterpolatedTransform sample(double time) const;

    [[nodiscard]] std::size_t size() const noexcept { return samples_.size(); }
    [[nodiscard]] bool empty() const noexcept { return samples_.empty(); }
    [[nodiscard]] double newestTime() const noexcept { return samples_.empty() ? 0.0 : samples_.back().time; }
    [[nodiscard]] double oldestTime() const noexcept { return samples_.empty() ? 0.0 : samples_.front().time; }
    void clear() noexcept { samples_.clear(); }

    /// A render delay that keeps two snapshots around the render time most of the time:
    /// two snapshot intervals plus the jitter, in the same unit as the arguments.
    [[nodiscard]] static constexpr double recommendedDelay(double snapshotInterval, double jitter) noexcept {
        return 2.0 * snapshotInterval + jitter;
    }

private:
    InterpolationConfig config_;
    std::deque<TransformSample> samples_; ///< Ascending by time.
};

} // namespace cynodyr
