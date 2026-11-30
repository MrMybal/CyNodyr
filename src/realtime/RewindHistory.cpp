#include <cynodyr/realtime/RewindHistory.h>

#include <algorithm>
#include <cmath>

namespace cynodyr {

void RewindHistory::record(double time, NetEntityId entity, const WorldPos &position, double radius) {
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

bool RewindHistory::sampleAt(const std::deque<Sample> &track, double time, WorldPos &position, double &radius) {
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

std::optional<WorldPos> RewindHistory::positionAt(NetEntityId entity, double time) const {
    const auto it = tracks_.find(entity);
    WorldPos position;
    double radius = 0.0;
    if (it == tracks_.end() || !sampleAt(it->second, time, position, radius)) {
        return std::nullopt;
    }
    return position;
}

std::optional<RayHit> RewindHistory::raycast(const WorldPos &origin, const Vec3d &direction, double maxDistance,
                                             double time, NetEntityId ignore) const {
    const double len = length(direction);
    if (len <= 0.0 || maxDistance <= 0.0) {
        return std::nullopt;
    }
    const Vec3d dir = direction * (1.0 / len);
    std::optional<RayHit> best;
    for (const auto &[id, track] : tracks_) {
        if (id == ignore) {
            continue;
        }
        WorldPos center;
        double radius = 0.0;
        if (!sampleAt(track, time, center, radius)) {
            continue;
        }
        // Ray / sphere, relative to the origin so that the arithmetic stays small at 10^7 m.
        const Vec3d toCenter = center - origin;
        const double along = dot(toCenter, dir);
        const double perpSq = lengthSquared(toCenter) - along * along;
        const double radiusSq = radius * radius;
        if (perpSq > radiusSq) {
            continue;
        }
        const double half = std::sqrt(radiusSq - perpSq);
        double entry = along - half;
        if (entry < 0.0) {
            if (along + half < 0.0) {
                continue; // the sphere is behind the origin
            }
            entry = 0.0; // the origin is inside it
        }
        if (entry > maxDistance) {
            continue;
        }
        if (!best || entry < best->distance) {
            best = RayHit{id, entry, origin + dir * entry, center};
        }
    }
    return best;
}

} // namespace cynodyr
