#include <cynodyr/replication/SnapshotCodec.h>
#include "Trace.h"

#include <algorithm>
#include <cstring>

namespace cynodyr {

namespace {

// Field mask of an entity delta.
constexpr std::uint8_t kPosX = 1u << 0;
constexpr std::uint8_t kPosY = 1u << 1;
constexpr std::uint8_t kPosZ = 1u << 2;
constexpr std::uint8_t kRotation = 1u << 3;
constexpr std::uint8_t kVelocity = 1u << 4;
constexpr std::uint8_t kPayload = 1u << 5;
constexpr std::uint8_t kMeta = 1u << 6;
constexpr std::uint8_t kInputTick = 1u << 7;

constexpr std::size_t kMaxNacksPerAck = 64;
constexpr std::size_t kMaxNacksQueued = 256;

[[nodiscard]] std::uint64_t bitsOf(double v) noexcept {
    std::uint64_t bits;
    std::memcpy(&bits, &v, sizeof bits);
    return bits;
}
[[nodiscard]] double doubleOf(std::uint64_t bits) noexcept {
    double v;
    std::memcpy(&v, &bits, sizeof v);
    return v;
}

/// A coordinate is sent as the XOR of its bit pattern with the baseline's, low bytes only: a move
/// of a few metres at 10^4 km leaves the sign, the exponent and the top of the mantissa unchanged.
/// Lossless: the receiver rebuilds the exact double.
void writeCoordinate(ByteWriter &out, double baseline, double current) {
    std::uint64_t diff = bitsOf(baseline) ^ bitsOf(current);
    std::uint8_t count = 0;
    std::uint8_t bytes[8];
    while (diff != 0) {
        bytes[count++] = static_cast<std::uint8_t>(diff);
        diff >>= 8;
    }
    out.u8(count);
    out.raw(std::span<const std::uint8_t>(bytes, count));
}
[[nodiscard]] double readCoordinate(ByteReader &in, double baseline) {
    const std::uint8_t count = in.u8();
    if (count > 8) {
        in.fail();
        return baseline;
    }
    const auto bytes = in.raw(count);
    std::uint64_t diff = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        diff |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
    }
    return doubleOf(bitsOf(baseline) ^ diff);
}

[[nodiscard]] const EntityData &emptyData() {
    static const EntityData empty{};
    return empty;
}

} // namespace

namespace snapshot {

void encodeEntity(const EntityData &baseline, const EntityData &current, const INetSerializer &serializer,
                  ByteWriter &out) {
    const EntityState &b = baseline.state;
    const EntityState &c = current.state;
    std::uint8_t mask = 0;
    mask |= bitsOf(b.position.x) != bitsOf(c.position.x) ? kPosX : 0;
    mask |= bitsOf(b.position.y) != bitsOf(c.position.y) ? kPosY : 0;
    mask |= bitsOf(b.position.z) != bitsOf(c.position.z) ? kPosZ : 0;
    mask |= std::memcmp(&b.rotation, &c.rotation, sizeof(cyskalyr::Quat)) != 0 ? kRotation : 0;
    mask |= std::memcmp(&b.velocity, &c.velocity, sizeof(cyskalyr::Vec3)) != 0 ? kVelocity : 0;
    mask |= b.payload != c.payload ? kPayload : 0;
    const bool meta = baseline.typeId != current.typeId || baseline.owner != current.owner ||
                      baseline.authority != current.authority || baseline.flags != current.flags ||
                      baseline.layerMask != current.layerMask;
    mask |= meta ? kMeta : 0;
    mask |= baseline.lastInputTick != current.lastInputTick ? kInputTick : 0;

    out.u8(mask);
    if (mask & kMeta) {
        out.u32(current.typeId);
        out.varU(current.owner);
        out.varU(current.authority);
        out.varU(current.flags);
        out.varU(current.layerMask);
    }
    if (mask & kInputTick) {
        out.varU(current.lastInputTick);
    }
    if (mask & kPosX) {
        writeCoordinate(out, b.position.x, c.position.x);
    }
    if (mask & kPosY) {
        writeCoordinate(out, b.position.y, c.position.y);
    }
    if (mask & kPosZ) {
        writeCoordinate(out, b.position.z, c.position.z);
    }
    if (mask & kRotation) {
        out.f32(c.rotation.x);
        out.f32(c.rotation.y);
        out.f32(c.rotation.z);
        out.f32(c.rotation.w);
    }
    if (mask & kVelocity) {
        out.f32(c.velocity.x);
        out.f32(c.velocity.y);
        out.f32(c.velocity.z);
    }
    if (mask & kPayload) {
        // The type that frames the payload is the current one: it travels in the same delta.
        serializer.encodeDelta(current.typeId, b.payload, c.payload, out);
    }
}

bool decodeEntity(const EntityData &baseline, ByteReader &in, const INetSerializer &serializer,
                  std::size_t maxPayloadSize, EntityData &out) {
    out = baseline;
    const std::uint8_t mask = in.u8();
    if (mask & kMeta) {
        out.typeId = in.u32();
        out.owner = static_cast<NodeId>(in.varUBounded(0xFFFFFFFFu));
        out.authority = static_cast<NodeId>(in.varUBounded(0xFFFFFFFFu));
        out.flags = static_cast<std::uint32_t>(in.varUBounded(0xFFFFFFFFu));
        out.layerMask = static_cast<std::uint32_t>(in.varUBounded(0xFFFFFFFFu));
    }
    if (mask & kInputTick) {
        out.lastInputTick = static_cast<Tick>(in.varUBounded(0xFFFFFFFFu));
    }
    if (mask & kPosX) {
        out.state.position.x = readCoordinate(in, baseline.state.position.x);
    }
    if (mask & kPosY) {
        out.state.position.y = readCoordinate(in, baseline.state.position.y);
    }
    if (mask & kPosZ) {
        out.state.position.z = readCoordinate(in, baseline.state.position.z);
    }
    if (mask & kRotation) {
        out.state.rotation.x = in.f32();
        out.state.rotation.y = in.f32();
        out.state.rotation.z = in.f32();
        out.state.rotation.w = in.f32();
    }
    if (mask & kVelocity) {
        out.state.velocity.x = in.f32();
        out.state.velocity.y = in.f32();
        out.state.velocity.z = in.f32();
    }
    if (!in.ok()) {
        return false;
    }
    if (mask & kPayload) {
        std::vector<std::uint8_t> payload;
        if (!serializer.decodeDelta(out.typeId, baseline.state.payload, in, payload, maxPayloadSize)) {
            return false;
        }
        out.state.payload = std::move(payload);
    }
    return in.ok();
}

} // namespace snapshot

// ---------------------------------------------------------------------------------------------------
// SnapshotSender
// ---------------------------------------------------------------------------------------------------

SnapshotSender::SnapshotSender(const INetSerializer &serializer, const SnapshotLimits &limits)
    : serializer_(&serializer), limits_(limits) {}

void SnapshotSender::reset() {
    records_.clear();
    pendingDespawns_.clear();
    inFlight_.clear();
}

void SnapshotSender::setRelevant(std::span<const Relevance> relevant, double fallbackHz) {
    ++stamp_;
    for (const Relevance &r : relevant) {
        auto it = records_.find(r.id);
        if (it == records_.end()) {
            if (r.hz <= 0.0) {
                continue; // hysteresis band: not worth starting to replicate
            }
            it = records_.emplace(r.id, Record{}).first;
            pendingDespawns_.erase(r.id); // it is back: the new full state supersedes the despawn
        }
        it->second.hz = r.hz > 0.0 ? r.hz : fallbackHz;
        it->second.stamp = stamp_;
    }
    for (auto it = records_.begin(); it != records_.end();) {
        if (it->second.stamp != stamp_) {
            if (it->second.everSent) {
                pendingDespawns_[it->first] = ++despawnGeneration_;
            }
            it = records_.erase(it);
        } else {
            ++it;
        }
    }
}

void SnapshotSender::beginTick(double dtSeconds) {
    for (auto &[id, record] : records_) {
        record.accumulator = std::min(record.accumulator + record.hz * dtSeconds, 1.0e6);
    }
}

bool SnapshotSender::buildPacket(const EntityWorld &world, Tick serverTick, Tick lastInputTick, TimeUs now,
                                 std::size_t maxBytes, std::size_t hardMaxBytes, ByteWriter &out) {
    CYNODYR_SCOPE("SnapshotSender::buildPacket");
    struct Candidate {
        NetEntityId id;
        Record *record;
        const NetEntity *entity;
        double priority;
    };
    std::vector<Candidate> candidates;
    for (auto &[id, record] : records_) {
        const NetEntity *entity = world.find(id);
        if (entity == nullptr) {
            continue; // destroyed: removed from the relevant set on the next refresh
        }
        const std::uint32_t ackedVersion = record.acked ? record.acked->version : 0;
        if (entity->version == ackedVersion) {
            record.accumulator = std::min(record.accumulator, 1.0); // idle: the next change goes out at once
            continue;
        }
        if (entity->version == record.sentVersion && now - record.sentUs < resendDelayUs_) {
            continue; // already on its way
        }
        if (record.accumulator < 1.0) {
            continue; // not due at this entity's rate
        }
        candidates.push_back({id, &record, entity, record.accumulator * static_cast<double>(entity->priority)});
    }
    if (candidates.empty() && pendingDespawns_.empty()) {
        return false;
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
        return a.priority != b.priority ? a.priority > b.priority : a.id < b.id;
    });

    out.clear();
    out.u8(kSnapshotPacketKind);
    out.varU(nextSeq_);
    out.u32(serverTick);
    out.varU(lastInputTick);

    InFlight packet;
    packet.seq = nextSeq_;

    // Despawns first: they are small and free the receiver's memory.
    const std::size_t despawnCount = std::min(pendingDespawns_.size(), limits_.maxDespawnsPerPacket);
    std::size_t written = 0;
    {
        ByteWriter list;
        for (const auto &[id, generation] : pendingDespawns_) {
            if (written == despawnCount || out.size() + list.size() + 12 > maxBytes) {
                break;
            }
            list.varU(id.value);
            packet.despawns.emplace_back(id, generation);
            ++written;
        }
        out.varU(written);
        out.raw(list.view());
    }

    std::size_t misses = 0;
    for (const Candidate &c : candidates) {
        const EntityData &baseline = c.record->acked ? c.record->acked->data : emptyData();
        const std::uint32_t baselineVersion = c.record->acked ? c.record->acked->version : 0;
        scratch_.clear();
        snapshot::encodeEntity(baseline, c.entity->data, *serializer_, scratch_);
        const std::size_t before = out.size();
        out.varU(c.id.value);
        out.varU(c.entity->version);
        out.varU(baselineVersion);
        out.varU(scratch_.size());
        out.raw(scratch_.view());
        if (out.size() > maxBytes) {
            const bool fitsLater = out.size() <= hardMaxBytes;
            out.truncate(before);
            if (fitsLater && packet.entities.empty() && misses == 0) {
                out.clear();
                return false; // let the budget accumulate for the most urgent entity
            }
            if (++misses >= 4) {
                break; // the packet is full; what did not fit keeps accumulating priority
            }
            continue;
        }
        c.record->sentVersion = c.entity->version;
        c.record->everSent = true;
        c.record->sentUs = now;
        c.record->accumulator = 0.0;
        packet.entities.emplace_back(c.id, world.snapshotOf(*c.entity));
        ++stats_.entityUpdates;
        stats_.fullUpdates += baselineVersion == 0 ? 1 : 0;
    }
    if (packet.entities.empty() && packet.despawns.empty()) {
        out.clear();
        return false;
    }
    stats_.despawns += packet.despawns.size();
    ++stats_.packets;
    stats_.bytes += out.size();
    ++nextSeq_;
    inFlight_.push_back(std::move(packet));
    while (inFlight_.size() > limits_.maxInFlightPackets) {
        markLost(inFlight_.front());
        inFlight_.pop_front();
    }
    return true;
}

void SnapshotSender::applyAck(const InFlight &packet) {
    for (const auto &[id, snap] : packet.entities) {
        const auto it = records_.find(id);
        if (it == records_.end()) {
            continue;
        }
        if (packet.seq < it->second.minAckSeq) {
            continue; // sent before the receiver said it lost this entity's baseline: not applied
        }
        if (!it->second.acked || snap->version > it->second.acked->version) {
            it->second.acked = snap;
        }
    }
    for (const auto &[id, generation] : packet.despawns) {
        const auto it = pendingDespawns_.find(id);
        if (it != pendingDespawns_.end() && it->second == generation) {
            pendingDespawns_.erase(it);
        }
    }
    ++stats_.packetsAcked;
}

void SnapshotSender::markLost(const InFlight &packet) {
    // Do not wait for the resend timer: what this packet carried is due again now.
    for (const auto &[id, snap] : packet.entities) {
        const auto it = records_.find(id);
        if (it != records_.end() && it->second.sentVersion == snap->version) {
            it->second.sentUs = 0;
            it->second.accumulator = std::max(it->second.accumulator, 1.0);
        }
    }
    ++stats_.packetsLost;
}

bool SnapshotSender::onAck(ByteReader &in) {
    CYNODYR_SCOPE("SnapshotSender::onAck");
    const std::uint64_t ackSeq64 = in.varU();
    const std::uint32_t ackBits = in.u32();
    const std::uint64_t nackCount = in.varUBounded(kMaxNacksPerAck);
    if (!in.ok() || ackSeq64 >= nextSeq_) {
        return false; // acknowledges a packet that was never sent
    }
    for (std::uint64_t i = 0; i < nackCount; ++i) {
        const NetEntityId id{in.varU()};
        if (!in.ok()) {
            return false;
        }
        const auto it = records_.find(id);
        if (it != records_.end() && it->second.acked) {
            // The receiver lost the baseline: start over from a full state. Nothing sent before now
            // may confirm a baseline. The receiver repeats its report until the full state reaches
            // it; those repetitions find no baseline here and change nothing: the full state is on
            // its way, and the resend timer covers its loss.
            it->second.acked.reset();
            it->second.minAckSeq = nextSeq_;
            it->second.sentVersion = 0;
            it->second.sentUs = 0;
            it->second.accumulator = std::max(it->second.accumulator, 1.0);
        }
    }
    const std::uint32_t ackSeq = static_cast<std::uint32_t>(ackSeq64);
    if (ackSeq == 0) {
        return true;
    }
    for (auto it = inFlight_.begin(); it != inFlight_.end();) {
        if (it->seq > ackSeq) {
            break; // in-flight packets are ordered by sequence
        }
        const std::uint32_t age = ackSeq - it->seq;
        const bool acked = age == 0 || (age <= 32 && (ackBits & (1u << (age - 1))) != 0);
        if (acked) {
            applyAck(*it);
            it = inFlight_.erase(it);
        } else if (age > 32) {
            markLost(*it);
            it = inFlight_.erase(it);
        } else {
            ++it; // still inside the acknowledgement window: may be reported by a later ack
        }
    }
    return true;
}

bool SnapshotSender::synchronized(const EntityWorld &world) const {
    if (!pendingDespawns_.empty()) {
        return false;
    }
    for (const auto &[id, record] : records_) {
        const NetEntity *entity = world.find(id);
        if (entity != nullptr && (!record.acked || record.acked->version != entity->version)) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------
// SnapshotReceiver
// ---------------------------------------------------------------------------------------------------

SnapshotReceiver::SnapshotReceiver(const INetSerializer &serializer, const SnapshotLimits &limits)
    : serializer_(&serializer), limits_(limits) {}

const Replica *SnapshotReceiver::find(NetEntityId id) const noexcept {
    const auto it = replicas_.find(id);
    return it == replicas_.end() ? nullptr : &it->second;
}

Replica *SnapshotReceiver::find(NetEntityId id) noexcept {
    const auto it = replicas_.find(id);
    return it == replicas_.end() ? nullptr : &it->second;
}

void SnapshotReceiver::erase(NetEntityId id) {
    replicas_.erase(id);
    history_.erase(id);
}

void SnapshotReceiver::resetStream() {
    history_.clear();
    nacks_.clear();
    lastSeq_ = 0;
    ackBits_ = 0;
    acceptAnyVersion_ = true;
}

void SnapshotReceiver::clear() {
    resetStream();
    replicas_.clear();
    lastServerTick_ = 0;
    acceptAnyVersion_ = false;
}

Status SnapshotReceiver::onPacket(std::span<const std::uint8_t> packet, SnapshotHeader &header, Changes &changes) {
    CYNODYR_SCOPE("SnapshotReceiver::onPacket");
    ByteReader in(packet);
    if (in.u8() != kSnapshotPacketKind) {
        return ErrorCode::Malformed;
    }
    const std::uint64_t seq64 = in.varUBounded(0xFFFFFFFFu);
    header.seq = static_cast<std::uint32_t>(seq64);
    header.serverTick = in.u32();
    header.lastInputTick = static_cast<Tick>(in.varUBounded(0xFFFFFFFFu));
    const std::uint64_t despawnCount = in.varUBounded(limits_.maxDespawnsPerPacket);
    if (!in.ok() || header.seq == 0) {
        return ErrorCode::Malformed;
    }
    if (header.seq <= lastSeq_) {
        return ErrorCode::OutOfRange; // late or duplicated: a newer packet already superseded it
    }

    for (std::uint64_t i = 0; i < despawnCount; ++i) {
        const NetEntityId id{in.varU()};
        if (!in.ok()) {
            return ErrorCode::Malformed;
        }
        nacks_.erase(std::remove(nacks_.begin(), nacks_.end(), id), nacks_.end());
        if (replicas_.erase(id) != 0) {
            history_.erase(id);
            changes.despawned.push_back(id);
        }
    }
    while (!in.atEnd()) {
        const NetEntityId id{in.varU()};
        const std::uint32_t version = static_cast<std::uint32_t>(in.varUBounded(0xFFFFFFFFu));
        const std::uint32_t baselineVersion = static_cast<std::uint32_t>(in.varUBounded(0xFFFFFFFFu));
        const std::uint64_t length = in.varU();
        if (!in.ok() || !id.valid() || version == 0 || length > in.remaining()) {
            return ErrorCode::Malformed;
        }
        const auto body = in.raw(static_cast<std::size_t>(length));

        auto &history = history_[id];
        const auto existing = replicas_.find(id);
        const bool known = existing != replicas_.end();
        if (known && version <= existing->second.version) {
            // Nothing new, unless a new sender took over (host migration): its copy is then the
            // truth even when it is older, once.
            bool fromThisStream = !acceptAnyVersion_;
            for (const auto &snap : history) {
                fromThisStream = fromThisStream || snap->version == version;
            }
            if (fromThisStream) {
                if (baselineVersion == 0) {
                    nacks_.erase(std::remove(nacks_.begin(), nacks_.end(), id), nacks_.end());
                }
                continue;
            }
        }
        const EntityData *baseline = &emptyData();
        if (baselineVersion != 0) {
            baseline = nullptr;
            for (const auto &snap : history) {
                if (snap->version == baselineVersion) {
                    baseline = &snap->data;
                    break;
                }
            }
            if (baseline == nullptr) {
                // Rare (the history overflowed): ask for a full state, and keep asking until one
                // arrives, since the request itself travels in an unreliable datagram.
                if (nacks_.size() < kMaxNacksQueued && std::find(nacks_.begin(), nacks_.end(), id) == nacks_.end()) {
                    nacks_.push_back(id);
                }
                continue;
            }
        }
        auto snap = std::make_shared<EntitySnapshot>();
        snap->version = version;
        ByteReader bodyReader(body);
        if (!snapshot::decodeEntity(*baseline, bodyReader, *serializer_, limits_.maxPayloadSize, snap->data) ||
            !bodyReader.atEnd()) {
            return ErrorCode::Malformed;
        }
        if (baselineVersion == 0) {
            nacks_.erase(std::remove(nacks_.begin(), nacks_.end(), id), nacks_.end()); // the full state arrived
        }
        Replica &replica = replicas_[id];
        replica.id = id;
        replica.data = snap->data;
        replica.version = version;
        replica.serverTick = header.serverTick;
        (known ? changes.updated : changes.spawned).push_back(id);

        // Baselines older than the one just used can no longer be referenced: the sender's choice of
        // baseline only moves forward.
        while (!history.empty() && history.front()->version < baselineVersion) {
            history.pop_front();
        }
        history.push_back(std::move(snap));
        while (history.size() > limits_.maxHistory) {
            history.pop_front();
        }
    }

    const std::uint32_t advance = header.seq - lastSeq_;
    ackBits_ = advance > 32 ? 0u : (advance == 32 ? 0u : (ackBits_ << advance));
    if (lastSeq_ != 0 && advance <= 32) {
        ackBits_ |= 1u << (advance - 1);
    }
    lastSeq_ = header.seq;
    lastServerTick_ = std::max(lastServerTick_, header.serverTick);
    return {};
}

void SnapshotReceiver::writeAck(ByteWriter &out) {
    out.varU(lastSeq_);
    out.u32(ackBits_);
    const std::size_t count = std::min(nacks_.size(), kMaxNacksPerAck);
    out.varU(count);
    for (std::size_t i = 0; i < count; ++i) {
        out.varU(nacks_[i].value); // repeated in every acknowledgement until the full state arrives
    }
}

} // namespace cynodyr
