#pragma once

/// @file RateLimiter.h
/// Anti-flood protection: a token bucket per PeerId. Every inbound frame class (inputs, RPCs,
/// control) is charged against a bucket before it is decoded any further.

#include <cynodyr/core/Types.h>

#include <cstdint>
#include <unordered_map>

namespace cynodyr {

struct RateLimitConfig {
    double tokensPerSecond{60.0}; ///< Sustained rate.
    double burst{120.0};          ///< Bucket capacity: what may be spent at once.
};

/// A single token bucket. Starts full.
class TokenBucket {
public:
    TokenBucket() = default;
    TokenBucket(const RateLimitConfig &config, TimeUs now) noexcept
        : config_(config), tokens_(config.burst), lastUs_(now) {}

    /// Spends `cost` tokens if they are available.
    [[nodiscard]] bool consume(TimeUs now, double cost = 1.0) noexcept;
    [[nodiscard]] double tokens() const noexcept { return tokens_; }

private:
    RateLimitConfig config_{};
    double tokens_{0.0};
    TimeUs lastUs_{0};
};

/// Token buckets keyed by peer, with a count of refused requests per peer.
class RateLimiter {
public:
    explicit RateLimiter(const RateLimitConfig &config = {}) noexcept : config_(config) {}

    /// True when the request may proceed; false counts as a violation of `peer`.
    [[nodiscard]] bool allow(const PeerId &peer, TimeUs now, double cost = 1.0);

    /// Requests refused for `peer` since it was first seen (or since forget()).
    [[nodiscard]] std::uint64_t violations(const PeerId &peer) const;
    [[nodiscard]] std::uint64_t totalViolations() const noexcept { return totalViolations_; }

    /// Drops the state of a peer that left.
    void forget(const PeerId &peer);
    void setConfig(const RateLimitConfig &config) noexcept { config_ = config; }

private:
    struct Entry {
        TokenBucket bucket;
        std::uint64_t violations{0};
    };
    RateLimitConfig config_;
    std::unordered_map<PeerId, Entry> entries_;
    std::uint64_t totalViolations_{0};
};

} // namespace cynodyr
