#include <cynodyr/realtime/InterpolationBuffer.h>
#include "Trace.h"

#include <algorithm>

namespace cynodyr {

void InterpolationBuffer::push(const TransformSample &sample) {
    if (samples_.empty() || sample.time > samples_.back().time) {
        samples_.push_back(sample);
    } else {
        const auto it = std::lower_bound(samples_.begin(), samples_.end(), sample.time,
                                         [](const TransformSample &s, double time) { return s.time < time; });
        if (it != samples_.end() && it->time == sample.time) {
            *it = sample;
        } else {
            samples_.insert(it, sample);
        }
    }
    while (samples_.size() > config_.capacity) {
        samples_.pop_front();
    }
}

InterpolatedTransform InterpolationBuffer::sample(double time) const {
    CYNODYR_SCOPE("InterpolationBuffer::sample");
    InterpolatedTransform out;
    if (samples_.empty()) {
        return out;
    }
    out.valid = true;
    const TransformSample &oldest = samples_.front();
    const TransformSample &newest = samples_.back();
    if (time <= oldest.time) {
        out.clamped = time < oldest.time;
        out.position = oldest.position;
        out.rotation = oldest.rotation;
        out.velocity = oldest.velocity;
        return out;
    }
    if (time >= newest.time) {
        // Late snapshot: continue along the last known velocity, for a bounded time.
        double ahead = time - newest.time;
        out.extrapolated = ahead > 0.0;
        if (ahead > config_.maxExtrapolation) {
            ahead = config_.maxExtrapolation;
            out.clamped = true;
        }
        const double seconds = ahead * config_.secondsPerUnit;
        out.position = {newest.position.x + static_cast<double>(newest.velocity.x) * seconds,
                        newest.position.y + static_cast<double>(newest.velocity.y) * seconds,
                        newest.position.z + static_cast<double>(newest.velocity.z) * seconds};
        out.rotation = newest.rotation;
        out.velocity = newest.velocity;
        return out;
    }
    // First sample strictly after `time`; its predecessor is at or before it.
    const auto after = std::upper_bound(samples_.begin(), samples_.end(), time,
                                        [](double t, const TransformSample &s) { return t < s.time; });
    const TransformSample &b = *after;
    const TransformSample &a = *(after - 1);
    const double t = (time - a.time) / (b.time - a.time);
    out.position = lerp(a.position, b.position, t);
    out.rotation = cyskalyr::nlerp(a.rotation, b.rotation, static_cast<float>(t));
    const float tf = static_cast<float>(t);
    out.velocity = {a.velocity.x + (b.velocity.x - a.velocity.x) * tf, a.velocity.y + (b.velocity.y - a.velocity.y) * tf,
                    a.velocity.z + (b.velocity.z - a.velocity.z) * tf};
    return out;
}

} // namespace cynodyr
