#pragma once

/// @file BandwidthBudget.h
/// Send budget of one session, driven by cytransport::LinkMetrics: a byte bucket whose refill rate
/// follows the bandwidth the transport estimates, bounded by what the game allows per client.

#include <cynodyr/core/Types.h>

#include <CyTransport/Types.hpp>

#include <cstddef>
#include <cstdint>

namespace cynodyr {

struct BandwidthConfig {
    std::uint64_t maxBps{512'000};   ///< Ceiling the game grants one session, in bits per second.
    std::uint64_t minBps{32'000};    ///< Floor: never throttle below this.
    double linkShare{0.75};          ///< Fraction of LinkMetrics::estimatedBandwidthBps CyNodyr may use.
    double burstSeconds{0.10};       ///< Bucket capacity, as seconds of the current rate.
    std::size_t minBurstBytes{1400}; ///< Capacity floor: one full datagram always fits eventually.
    double lossBackoffStart{0.20};   ///< Loss ratio above which the rate is reduced (congestion signal).
    double lossBackoffFactor{0.5};   ///< Rate multiplier at 100 % loss; interpolated above the threshold.
};

class BandwidthBudget {
public:
    explicit BandwidthBudget(const BandwidthConfig &config = {}) noexcept;

    /// Recomputes the rate from the link metrics and refills the bucket for the time elapsed.
    void update(const cytransport::LinkMetrics &metrics, TimeUs now) noexcept;

    /// Bytes that may be sent now.
    [[nodiscard]] std::size_t available() const noexcept;

    /// Charges `bytes`; the bucket may go slightly negative so that one packet is never split.
    void consume(std::size_t bytes) noexcept;

    [[nodiscard]] std::uint64_t currentBps() const noexcept { return currentBps_; }
    [[nodiscard]] std::uint64_t totalBytes() const noexcept { return totalBytes_; }

private:
    BandwidthConfig config_;
    std::uint64_t currentBps_;
    double tokens_;
    TimeUs lastUs_{0};
    bool started_{false};
    std::uint64_t totalBytes_{0};
};

} // namespace cynodyr
