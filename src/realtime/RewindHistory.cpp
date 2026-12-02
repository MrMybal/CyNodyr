#include <cynodyr/realtime/RewindHistory.h>
#include "Trace.h"

#include <cyskalyr/geom/Intersections.h>
#include <cyskalyr/geom/Ray.h>
#include <cyskalyr/geom/Sphere.h>

#include <algorithm>

namespace cynodyr {

void RewindHistory::record(double time, NetEntityId entity, const cyskalyr::DVec3 &position, double radius) {
    auto &track = tracks_[entity];
    if (!track.empty() && time <= track.back().time) {
        track.back() = {track.back().time, position, radius}; // same instant: keep the latest
        return;
    }
    track.push_back({time, position, radius});
    while (track.size() > config_.capacityPerEntity) {
        track.pop_front();
    }
}

void RewindHistory::forget(NetEntityId entity) { tracks_.erase(entity); }

void RewindHistory::prune(double now) {
    const double horizon = now - config_.maxRewind;
    for (auto &[id, track] : tracks_) {
        // Keep one sample at or before the horizon: it is the left end of the oldest interpolation.
        while (track.size() >= 2 && track[1].time <= horizon) {
            track.pop_front();
        }
    }
}

double RewindHistory::clampTime(double requestedTime, double now) const noexcept {
    return std::clamp(requestedTime, now - config_.maxRewind, now);
}

bool RewindHistory::sampleAt(const std::deque<Sample> &track, double time, cyskalyr::DVec3 &position, double &radius) {
    if (track.empty()) {
        return false;
    }
    if (time <= track.front().time) {
        position = track.front().position;
        radius = track.front().radius;
        return true;
    }
    if (time >= track.back().time) {
        position = track.back().position;
        radius = track.back().radius;
        return true;
    }
    const auto after = std::upper_bound(track.begin(), track.end(), time,
                                        [](double t, const Sample &s) { return t < s.time; });
    const Sample &b = *after;
    const Sample &a = *(after - 1);
    const double t = (time - a.time) / (b.time - a.time);
    position = lerp(a.position, b.position, t);
    radius = a.radius + (b.radius - a.radius) * t;
    return true;
}

std::optional<cyskalyr::DVec3> RewindHistory::positionAt(NetEntityId entity, double time) const {
    const auto it = tracks_.find(entity);
    cyskalyr::DVec3 position;
    double radius = 0.0;
    if (it == tracks_.end() || !sampleAt(it->second, time, position, radius)) {
        return std::nullopt;
    }
    return position;
}

std::optional<RayHit> RewindHistory::raycast(const cyskalyr::DVec3 &origin, const cyskalyr::DVec3 &direction, double maxDistance,
                                             double time, NetEntityId ignore) const {
    CYNODYR_SCOPE("RewindHistory::raycast");
    if (!(cyskalyr::lengthSquared(direction) > 0.0) || !(maxDistance > 0.0)) {
        return std::nullopt;
    }
    const cyskalyr::DRay ray{origin, cyskalyr::normalize(direction)};
    std::optional<RayHit> best;
    for (const auto &[id, track] : tracks_) {
        if (id == ignore) {
            continue;
        }
        cyskalyr::DVec3 center;
        double radius = 0.0;
        if (!sampleAt(track, time, center, radius)) {
            continue;
        }
        // Entry 0 when the origin is inside the sphere; a sphere behind the origin is missed.
        const cyskalyr::DRayInterval span = cyskalyr::intersect(ray, cyskalyr::DSphere{center, radius});
        if (!span || span.entry > maxDistance) {
            continue;
        }
        if (!best || span.entry < best->distance) {
            best = RayHit{id, span.entry, origin + ray.direction * span.entry, center};
        }
    }
    return best;
}

} // namespace cynodyr
