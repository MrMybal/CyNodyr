#include <cynodyr/core/RateLimiter.h>

#include <algorithm>

namespace cynodyr {

bool TokenBucket::consume(TimeUs now, double cost) noexcept {
    if (now > lastUs_) {
        tokens_ = std::min(config_.burst,
                           tokens_ + config_.tokensPerSecond * static_cast<double>(now - lastUs_) / 1'000'000.0);
        lastUs_ = now;
    }
    if (tokens_ < cost) {
        return false;
    }
    tokens_ -= cost;
    return true;
}

bool RateLimiter::allow(const PeerId &peer, TimeUs now, double cost) {
    auto it = entries_.find(peer);
    if (it == entries_.end()) {
        it = entries_.emplace(peer, Entry{TokenBucket{config_, now}, 0}).first;
    }
    if (it->second.bucket.consume(now, cost)) {
        return true;
    }
    ++it->second.violations;
    ++totalViolations_;
    return false;
}

std::uint64_t RateLimiter::violations(const PeerId &peer) const {
    const auto it = entries_.find(peer);
    return it == entries_.end() ? 0 : it->second.violations;
}

void RateLimiter::forget(const PeerId &peer) { entries_.erase(peer); }

} // namespace cynodyr
