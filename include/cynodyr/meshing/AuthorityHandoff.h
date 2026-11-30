#pragma once

/// @file AuthorityHandoff.h
/// Moving the authority over an entity from one SimNode to another, atomically.
///
/// Two phases, coordinated through the ReplicationLayer (which routes the messages and holds the
/// entity's inbound traffic while they are in flight):
///
///   source S                      ReplicationLayer                    destination D
///   Prepare ───────────────────▶ holds inputs/RPCs for the entity ──▶ accepts? reserves
///           ◀──────────────────────────────────────────────────────── PrepareAck (or PrepareNack)
///   preCommit hook: flush the entity to the database and transfer its lease (asynchronous)
///   release: final state, S demotes itself to a ghost
///   Commit ────────────────────▶ routes the entity to D ─────────────▶ acquire: promotes its ghost
///                                then releases what it held, to D
///           ◀──────────────────────────────────────────────────────── CommitAck
///
/// Invariant: at every instant at most one node simulates the entity. S stops in the very step that
/// emits Commit, D starts in the step that receives it; in between nobody does, and nothing is
/// lost because the ReplicationLayer queues what arrives. A refusal, a hook failure or a timeout
/// before Commit aborts the handoff and S simply keeps the entity.
///
/// The client is not involved: it talks to the ReplicationLayer only, keeps its session and its
/// prediction, and never sees the entity disappear.
///
/// AuthorityHandoff is the state machine of one SimNode, for both roles. It is transport-agnostic:
/// messages leave through Hooks::send and come back through onMessage().

#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/replication/NetEntity.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace cynodyr {

enum class HandoffMsg : std::uint8_t {
    Prepare = 1,
    PrepareAck = 2,
    PrepareNack = 3,
    Commit = 4,
    CommitAck = 5,
    Abort = 6,
};

/// Fixed part of every handoff message: u8 type | u64 handoffId | varU entity | u32 from | u32 to.
struct HandoffHeader {
    HandoffMsg type{HandoffMsg::Prepare};
    std::uint64_t handoffId{0};
    NetEntityId entity{};
    NodeId from{kInvalidNode};
    NodeId to{kInvalidNode};

    void write(ByteWriter &out) const;
    [[nodiscard]] static bool read(ByteReader &in, HandoffHeader &header);
    /// The node a router must deliver the message to.
    [[nodiscard]] NodeId recipient() const noexcept {
        return type == HandoffMsg::Prepare || type == HandoffMsg::Commit || type == HandoffMsg::Abort ? to : from;
    }
};

struct HandoffConfig {
    TimeUs prepareTimeoutUs{2'000'000};  ///< Source: time for the destination to answer Prepare.
    /// Source: time for the preCommit hook to complete; 0 (default) waits for it indefinitely. The
    /// hook transfers a lease: giving up on it while it may still succeed would leave the entity
    /// simulated here and leased there. A hook must therefore always call `done`.
    TimeUs preCommitTimeoutUs{0};
    /// Source: a commit that is never acknowledged (the destination died) is forgotten after this.
    TimeUs commitAckTimeoutUs{30'000'000};
    TimeUs reservationTimeoutUs{10'000'000}; ///< Destination: time a prepared handoff stays reserved.
    std::size_t maxConcurrent{256};      ///< Outgoing handoffs in flight at once.
    std::size_t maxEntitySize{16 * 1024};
};

struct HandoffStats {
    std::uint64_t started{0};
    std::uint64_t committed{0};    ///< Source: Commit emitted.
    std::uint64_t completed{0};    ///< Source: CommitAck received.
    std::uint64_t aborted{0};
    std::uint64_t acquired{0};     ///< Destination: entities taken over.
    std::uint64_t refused{0};      ///< Destination: Prepare answered with PrepareNack.
    double lastLatencyMs{0.0};     ///< Source: Prepare to CommitAck, last handoff.
    double worstLatencyMs{0.0};
    double totalLatencyMs{0.0};
};

class AuthorityHandoff {
public:
    using PreCommitDone = std::function<void(Status status, std::vector<std::uint8_t> extra)>;

    struct Hooks {
        /// Sends a handoff message towards the other node (through the ReplicationLayer).
        std::function<void(std::span<const std::uint8_t> message)> send;
        /// Destination: may this node take `entity` from `from`? Absent: yes.
        std::function<bool(NetEntityId entity, NodeId from)> accept;
        /// Source, after PrepareAck and before Commit: make the transfer durable (flush the entity,
        /// transfer its lease). Call `done` once, now or later; a non-Ok status aborts the handoff.
        /// `extra` travels with the Commit to the destination's acquire hook. Absent: nothing to do.
        std::function<void(NetEntityId entity, NodeId to, PreCommitDone done)> preCommit;
        /// Source: give up the entity. Fills its final state and version and stops simulating it.
        /// @return false when the entity is gone or no longer owned (the handoff is aborted).
        std::function<bool(NetEntityId entity, NodeId to, EntityData &data, std::uint32_t &version)> release;
        /// Destination: start simulating the entity from this state.
        std::function<void(NetEntityId entity, NodeId from, const EntityData &data, std::uint32_t version,
                           std::span<const std::uint8_t> extra)>
            acquire;
        /// Source: the handoff ended. `committed` false means the entity stayed here.
        std::function<void(NetEntityId entity, NodeId to, bool committed)> finished;
    };

    AuthorityHandoff(NodeId self, const HandoffConfig &config, Hooks hooks);

    /// Starts handing `entity` to node `to`.
    /// @return Ok, AlreadyExists (a handoff of this entity is in flight), Unavailable (too many).
    Status begin(NetEntityId entity, NodeId to, TimeUs now);

    /// A handoff message addressed to this node (starting at the HandoffMsg byte).
    void onMessage(std::span<const std::uint8_t> message, TimeUs now);

    /// Applies timeouts and runs the commits whose preCommit hook completed.
    void update(TimeUs now);

    /// True while this node is the source of a handoff of `entity` that is not finished.
    [[nodiscard]] bool outgoing(NetEntityId entity) const { return outgoing_.count(entity) != 0; }
    [[nodiscard]] std::size_t outgoingCount() const noexcept { return outgoing_.size(); }
    [[nodiscard]] const HandoffStats &stats() const noexcept { return stats_; }

private:
    enum class Phase : std::uint8_t { Preparing, PreCommit, ReadyToCommit, Committed };
    struct Outgoing {
        std::uint64_t id{0};
        NodeId to{kInvalidNode};
        Phase phase{Phase::Preparing};
        TimeUs startedUs{0};
        TimeUs phaseSinceUs{0};
        std::vector<std::uint8_t> extra;
    };
    struct Reservation {
        std::uint64_t id{0};
        NodeId from{kInvalidNode};
        TimeUs sinceUs{0};
    };
    void sendSimple(HandoffMsg type, std::uint64_t id, NetEntityId entity, NodeId from, NodeId to);
    void abort(NetEntityId entity, bool notifyPeer);
    void commit(NetEntityId entity, TimeUs now);

    NodeId self_;
    HandoffConfig config_;
    Hooks hooks_;
    std::unordered_map<NetEntityId, Outgoing> outgoing_;
    std::unordered_map<NetEntityId, Reservation> incoming_;
    /// preCommit completions, possibly delivered from inside the hook: applied by update().
    struct Completion {
        NetEntityId entity;
        std::uint64_t id;
        Status status;
        std::vector<std::uint8_t> extra;
    };
    std::shared_ptr<std::vector<Completion>> completions_;
    std::uint64_t nextId_{1};
    HandoffStats stats_;
};

} // namespace cynodyr
