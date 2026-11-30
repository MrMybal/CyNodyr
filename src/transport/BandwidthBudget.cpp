#include <cynodyr/transport/BandwidthBudget.h>

#include <algorithm>

namespace cynodyr {

BandwidthBudget::BandwidthBudget(const BandwidthConfig &config) noexcept
    : config_(config), currentBps_(config.maxBps),
      tokens_(std::max(static_cast<double>(config.maxBps) / 8.0 * config.burstSeconds,
                       static_cast<double>(config.minBurstBytes))) {}

void BandwidthBudget::update(const cytransport::LinkMetrics &metrics, TimeUs now) noexcept {
    double bps = static_cast<double>(config_.maxBps);
    if (metrics.estimatedBandwidthBps > 0) {
        bps = std::min(bps, static_cast<double>(metrics.estimatedBandwidthBps) * config_.linkShare);
    }
    if (metrics.packetLossRatio > config_.lossBackoffStart && config_.lossBackoffStart < 1.0) {
        const double t = std::min(
            1.0, (metrics.packetLossRatio - config_.lossBackoffStart) / (1.0 - config_.lossBackoffStart));
        bps *= 1.0 - t * (1.0 - config_.lossBackoffFactor);
    }
    bps = std::max(bps, static_cast<double>(config_.minBps));
    currentBps_ = static_cast<std::uint64_t>(bps);

    const double bytesPerSecond = bps / 8.0;
    const double capacity =
        std::max(bytesPerSecond * config_.burstSeconds, static_cast<double>(config_.minBurstBytes));
    if (!started_) {
        started_ = true;
        tokens_ = capacity;
    } else if (now > lastUs_) {
        tokens_ += bytesPerSecond * static_cast<double>(now - lastUs_) / 1'000'000.0;
    }
    tokens_ = std::min(tokens_, capacity);
    lastUs_ = now;
}

std::size_t BandwidthBudget::available() const noexcept {
    return tokens_ <= 0.0 ? 0 : static_cast<std::size_t>(tokens_);
}

void BandwidthBudget::consume(std::size_t bytes) noexcept {
    tokens_ -= static_cast<double>(bytes);
    totalBytes_ += bytes;
}

} // namespace cynodyr
