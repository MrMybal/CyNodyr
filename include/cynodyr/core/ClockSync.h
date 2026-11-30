#pragma once

/// @file ClockSync.h
/// Client-side estimation of the server clock from ping/pong exchanges on an unreliable channel.
///
/// Each pong yields a sample (round-trip time, clock offset). Jitter makes most samples
/// asymmetric, so the estimate is the mean offset of the samples with the lowest RTT of a sliding
/// window: those crossed the network with the least queueing in both directions.

#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/Types.h>

#include <cstddef>
#include <cstdint>
#include <deque>

namespace cynodyr {

struct ClockSyncConfig {
    std::size_t window{48};                  ///< Samples kept.
    std::size_t minSamples{8};               ///< Samples needed before converged() is true.
    TimeUs fastPingIntervalUs{50'000};       ///< Ping period until converged.
    TimeUs steadyPingIntervalUs{500'000};    ///< Ping period afterwards.
    TimeUs maxRttUs{5'000'000};              ///< Older pongs are discarded as stale.
};

class ClockSync {
public:
    explicit ClockSync(const ClockSyncConfig &config = {}) noexcept : config_(config) {}

    /// True when the next ping is due.
    [[nodiscard]] bool wantsPing(TimeUs localNow) const noexcept;

    /// Writes a ping body (sequence, local send time) and records that it was sent.
    void writePing(TimeUs localNow, ByteWriter &out);

    /// Server side: writes the pong body answering a ping body. False when the ping is malformed.
    [[nodiscard]] static bool writePong(ByteReader &ping, TimeUs serverTimeUs, ByteWriter &out);

    /// Client side: consumes a pong body. False when it is malformed, stale or duplicated.
    bool onPong(ByteReader &pong, TimeUs localNow);

    /// Feeds one sample directly (tests, alternative transports).
    void addSample(TimeUs rttUs, TimeUs offsetUs);

    [[nodiscard]] bool converged() const noexcept { return samples_.size() >= config_.minSamples; }
    /// Estimated (server clock - local clock), in microseconds.
    [[nodiscard]] TimeUs offsetUs() const noexcept { return offsetUs_; }
    [[nodiscard]] TimeUs serverTimeUs(TimeUs localNow) const noexcept { return localNow + offsetUs_; }
    /// Smoothed round-trip time and its mean deviation, in milliseconds.
    [[nodiscard]] double rttMs() const noexcept { return srttUs_ / 1000.0; }
    [[nodiscard]] double jitterMs() const noexcept { return rttVarUs_ / 1000.0; }
    [[nodiscard]] double minRttMs() const noexcept { return static_cast<double>(minRttUs_) / 1000.0; }
    [[nodiscard]] std::size_t sampleCount() const noexcept { return samples_.size(); }

    void reset() noexcept;

private:
    struct Sample {
        TimeUs rttUs;
        TimeUs offsetUs;
    };
    void recompute();

    ClockSyncConfig config_;
    std::deque<Sample> samples_;
    std::uint32_t nextSeq_{1};
    std::uint32_t lastPongSeq_{0};
    TimeUs lastPingUs_{0};
    bool pinged_{false};
    TimeUs offsetUs_{0};
    TimeUs minRttUs_{0};
    double srttUs_{0.0};
    double rttVarUs_{0.0};
};

} // namespace cynodyr
