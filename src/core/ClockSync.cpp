#include <cynodyr/core/ClockSync.h>

#include <cyskalyr/core/Scalar.h>

#include <algorithm>
#include <vector>

namespace cynodyr {

bool ClockSync::wantsPing(TimeUs localNow) const noexcept {
    if (!pinged_) {
        return true;
    }
    const TimeUs interval = converged() ? config_.steadyPingIntervalUs : config_.fastPingIntervalUs;
    return localNow - lastPingUs_ >= interval;
}

void ClockSync::writePing(TimeUs localNow, ByteWriter &out) {
    out.u32(nextSeq_++);
    out.i64(localNow);
    lastPingUs_ = localNow;
    pinged_ = true;
}

bool ClockSync::writePong(ByteReader &ping, TimeUs serverTimeUs, ByteWriter &out) {
    const std::uint32_t seq = ping.u32();
    const std::int64_t clientSendUs = ping.i64();
    if (!ping.ok()) {
        return false;
    }
    out.u32(seq);
    out.i64(clientSendUs);
    out.i64(serverTimeUs);
    return true;
}

bool ClockSync::onPong(ByteReader &pong, TimeUs localNow) {
    const std::uint32_t seq = pong.u32();
    const TimeUs clientSendUs = pong.i64();
    const TimeUs serverTimeUs = pong.i64();
    if (!pong.ok() || seq == 0 || seq >= nextSeq_ || seq <= lastPongSeq_) {
        return false; // malformed, never sent, duplicated or reordered
    }
    const TimeUs rtt = localNow - clientSendUs;
    if (rtt < 0 || rtt > config_.maxRttUs) {
        return false;
    }
    lastPongSeq_ = seq;
    // The server stamped the pong half a round trip ago, on a symmetric path.
    addSample(rtt, serverTimeUs + rtt / 2 - localNow);
    return true;
}

void ClockSync::addSample(TimeUs rttUs, TimeUs offsetUs) {
    samples_.push_back({rttUs, offsetUs});
    while (samples_.size() > config_.window) {
        samples_.pop_front();
    }
    const double rtt = static_cast<double>(rttUs);
    if (samples_.size() == 1) {
        srttUs_ = rtt;
        rttVarUs_ = rtt / 2.0;
    } else {
        rttVarUs_ = 0.75 * rttVarUs_ + 0.25 * cyskalyr::abs(srttUs_ - rtt);
        srttUs_ = 0.875 * srttUs_ + 0.125 * rtt;
    }
    recompute();
}

void ClockSync::recompute() {
    std::vector<Sample> sorted(samples_.begin(), samples_.end());
    std::sort(sorted.begin(), sorted.end(), [](const Sample &a, const Sample &b) { return a.rttUs < b.rttUs; });
    minRttUs_ = sorted.front().rttUs;
    const std::size_t best = std::max<std::size_t>(1, sorted.size() / 6);
    double sum = 0.0;
    for (std::size_t i = 0; i < best; ++i) {
        sum += static_cast<double>(sorted[i].offsetUs);
    }
    offsetUs_ = cyskalyr::roundToI64(sum / static_cast<double>(best));
}

void ClockSync::reset() noexcept {
    samples_.clear();
    lastPongSeq_ = 0;
    pinged_ = false;
    offsetUs_ = 0;
    minRttUs_ = 0;
    srttUs_ = 0.0;
    rttVarUs_ = 0.0;
}

} // namespace cynodyr
