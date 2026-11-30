#pragma once

/// @file SnapshotCodec.h
/// Delta replication over unreliable datagrams, with per-entity acknowledged baselines.
///
/// The sender never assumes a datagram arrived. Each entity update is a delta against the last
/// version of that entity the receiver acknowledged (or a full state when there is none), so any
/// packet can be lost, duplicated or reordered without a resynchronisation: the next update simply
/// starts from the same baseline again.
///
///   SnapshotSender    server side, one per client: baselines, pacing by priority, despawns
///   SnapshotReceiver  client side: applies packets in sequence order, builds the acknowledgements
///
/// Packet (DatagramChannel::Snapshot):
///   u8 kind=1 | varU seq | u32 serverTick | varU lastInputTick
///   varU despawnCount | despawnCount * varU entityId
///   repeated until the end: varU entityId | varU version | varU baselineVersion | varU length | delta
///
/// Acknowledgement (inside the client frame): varU ackSeq | u32 ackBits | varU nackCount | ids

#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/replication/InterestGraph.h>
#include <cynodyr/replication/NetEntity.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace cynodyr {

inline constexpr std::uint8_t kSnapshotPacketKind = 1;

struct SnapshotLimits {
    std::size_t maxPayloadSize{4096};     ///< Largest entity payload accepted from the wire.
    std::size_t maxDespawnsPerPacket{64};
    std::size_t maxInFlightPackets{96};   ///< Unacknowledged packets remembered by the sender.
    std::size_t maxHistory{48};           ///< Versions of one entity a receiver keeps as baselines.
};

namespace snapshot {

/// Writes the fields of `current` that differ from `baseline`.
void encodeEntity(const EntityData &baseline, const EntityData &current, const INetSerializer &serializer,
                  ByteWriter &out);

/// Rebuilds an entity from `baseline` and a delta. @return false when the delta is malformed.
[[nodiscard]] bool decodeEntity(const EntityData &baseline, ByteReader &in, const INetSerializer &serializer,
                                std::size_t maxPayloadSize, EntityData &out);

} // namespace snapshot

struct SnapshotSenderStats {
    std::uint64_t packets{0};
    std::uint64_t bytes{0};
    std::uint64_t entityUpdates{0};
    std::uint64_t fullUpdates{0};
    std::uint64_t despawns{0};
    std::uint64_t packetsAcked{0};
    std::uint64_t packetsLost{0};
};

class SnapshotSender {
public:
    explicit SnapshotSender(const INetSerializer &serializer = defaultNetSerializer(),
                            const SnapshotLimits &limits = {});

    /// Declares what is relevant to the receiver now. Known entities absent from `relevant` are
    /// despawned on the receiver; entries with hz == 0 are kept only if already known.
    void setRelevant(std::span<const Relevance> relevant, double fallbackHz);

    /// Advances the per-entity pacing accumulators by one tick of `dtSeconds`.
    void beginTick(double dtSeconds);

    /// Delay after which an unacknowledged update is sent again.
    void setResendDelay(TimeUs delayUs) noexcept { resendDelayUs_ = delayUs; }

    /// Builds the next packet of at most `maxBytes` into `out` (cleared first): despawns, then the
    /// due entities by decreasing priority. An entity that waits gains priority until it is sent.
    /// `maxBytes` is what the bandwidth budget allows now and `hardMaxBytes` what a datagram can
    /// ever carry: when the most urgent entity only fits the latter, nothing is sent, so that the
    /// budget accumulates for it instead of being spent on smaller, less urgent entities.
    /// @return false when nothing is due or the budget must accumulate.
    bool buildPacket(const EntityWorld &world, Tick serverTick, Tick lastInputTick, TimeUs now, std::size_t maxBytes,
                     std::size_t hardMaxBytes, ByteWriter &out);

    /// Consumes an acknowledgement. @return false when it is malformed.
    bool onAck(ByteReader &in);

    /// True when the receiver acknowledged the current version of every relevant entity and every
    /// despawn.
    [[nodiscard]] bool synchronized(const EntityWorld &world) const;

    /// True when the receiver was sent `id` and has not been told to despawn it.
    [[nodiscard]] bool knows(NetEntityId id) const { return records_.count(id) != 0; }
    [[nodiscard]] std::size_t trackedCount() const noexcept { return records_.size(); }
    [[nodiscard]] const SnapshotSenderStats &stats() const noexcept { return stats_; }

    /// Forgets everything: the next updates are full states.
    void reset();

private:
    struct Record {
        std::shared_ptr<const EntitySnapshot> acked; ///< Baseline the receiver confirmed, or null.
        std::uint32_t sentVersion{0};
        bool everSent{false}; ///< The receiver may hold the entity: its removal must be announced.
        /// Packets older than this sequence cannot confirm a baseline: the receiver reported it
        /// could not decode the entity, so whatever was in flight then was not applied.
        std::uint32_t minAckSeq{0};
        TimeUs sentUs{0};
        double hz{0.0};
        double accumulator{1.0};
        std::uint64_t stamp{0};
    };
    struct InFlight {
        std::uint32_t seq{0};
        std::vector<std::pair<NetEntityId, std::shared_ptr<const EntitySnapshot>>> entities;
        std::vector<std::pair<NetEntityId, std::uint32_t>> despawns;
    };
    void applyAck(const InFlight &packet);
    void markLost(const InFlight &packet);

    const INetSerializer *serializer_;
    SnapshotLimits limits_;
    std::unordered_map<NetEntityId, Record> records_;
    std::unordered_map<NetEntityId, std::uint32_t> pendingDespawns_; ///< id -> generation
    std::deque<InFlight> inFlight_;
    std::uint32_t nextSeq_{1};
    std::uint32_t despawnGeneration_{0};
    std::uint64_t stamp_{0};
    TimeUs resendDelayUs_{150'000};
    SnapshotSenderStats stats_;
    ByteWriter scratch_;
};

/// A replicated entity as a client knows it.
struct Replica {
    NetEntityId id{};
    EntityData data{};
    std::uint32_t version{0};
    Tick serverTick{0}; ///< Server tick of the packet that carried this version.
};

struct SnapshotHeader {
    std::uint32_t seq{0};
    Tick serverTick{0};
    Tick lastInputTick{0}; ///< Newest input of this client the server received.
};

class SnapshotReceiver {
public:
    struct Changes {
        std::vector<NetEntityId> spawned;
        std::vector<NetEntityId> updated;
        std::vector<NetEntityId> despawned;
        void clear() {
            spawned.clear();
            updated.clear();
            despawned.clear();
        }
    };

    explicit SnapshotReceiver(const INetSerializer &serializer = defaultNetSerializer(),
                              const SnapshotLimits &limits = {});

    /// Applies one packet (starting at its kind byte).
    /// @return Ok and `header`/`changes` filled; OutOfRange when the packet is older than one
    ///         already applied (nothing changed, not an error of the sender); Malformed otherwise.
    Status onPacket(std::span<const std::uint8_t> packet, SnapshotHeader &header, Changes &changes);

    /// Writes the acknowledgement of everything applied so far.
    void writeAck(ByteWriter &out);

    [[nodiscard]] const std::unordered_map<NetEntityId, Replica> &replicas() const noexcept { return replicas_; }
    [[nodiscard]] const Replica *find(NetEntityId id) const noexcept;
    [[nodiscard]] Replica *find(NetEntityId id) noexcept;
    [[nodiscard]] std::uint32_t lastSeq() const noexcept { return lastSeq_; }
    [[nodiscard]] Tick lastServerTick() const noexcept { return lastServerTick_; }

    /// Removes a replica locally (host migration clean-up).
    void erase(NetEntityId id);

    /// A new sender takes over (host migration): sequence numbers and baselines restart, replicas
    /// are kept and accept whatever version the new sender holds.
    void resetStream();
    void clear();

private:
    const INetSerializer *serializer_;
    SnapshotLimits limits_;
    std::unordered_map<NetEntityId, Replica> replicas_;
    std::unordered_map<NetEntityId, std::deque<std::shared_ptr<const EntitySnapshot>>> history_;
    std::vector<NetEntityId> nacks_;
    std::uint32_t lastSeq_{0};
    std::uint32_t ackBits_{0};
    Tick lastServerTick_{0};
    bool acceptAnyVersion_{false};
};

} // namespace cynodyr
