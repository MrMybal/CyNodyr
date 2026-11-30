#pragma once

/// @file DistributedLease.h
/// Leases: who may write a persistent entity, decided by the database, so that two servers can
/// never both believe they own it (split-brain).
///
/// Before a SimNode takes authority over a persistent entity it acquires the entity's lease: a
/// record that names the holder, carries an epoch that grows at every change of holder, and expires
/// unless renewed. Every write of the entity is guarded by that record's version (a "fencing
/// token"): the database applies the write only if the lease is still the one the writer holds.
///
/// A node cut off from the mesh stops renewing. Once its lease expires another node acquires it,
/// the lease record changes, and whatever the isolated node still tries to write is rejected by
/// the database itself. It cannot overwrite the new owner's state, whatever it believes.
///
/// During an authority handoff the lease is transferred, not released and re-acquired: there is no
/// instant at which a third node could take it (see EntityLeaseKeeper and AuthorityHandoff.h).
///
/// Time is passed in by the caller. Nodes must agree on it within less than the lease duration
/// (they do when they use the clock of the database, or synchronised clocks).

#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/database/AsyncDbService.h>
#include <cynodyr/replication/NetEntity.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cynodyr {

struct LeaseConfig {
    std::string table{"cynodyr.leases"};
    TimeUs durationUs{5'000'000}; ///< A lease not renewed for this long can be taken by another node.
};

/// Proof of holding a lease, as of the last operation on it.
struct LeaseToken {
    std::string resource;
    NodeId holder{kInvalidNode};
    std::uint64_t epoch{0};   ///< Grows every time the lease changes hands.
    std::uint64_t version{0}; ///< Version of the lease record: the fencing token of guarded writes.
    TimeUs expiresAtUs{0};

    [[nodiscard]] bool valid() const noexcept { return holder != kInvalidNode && version != 0; }
    void write(ByteWriter &out) const;
    [[nodiscard]] static bool read(ByteReader &in, LeaseToken &token);
};

class DistributedLease {
public:
    using Callback = std::function<void(Result<LeaseToken>)>;

    DistributedLease(std::shared_ptr<AsyncDbService> db, NodeId self, const LeaseConfig &config = {});

    /// Takes the lease of `resource` when it is free, expired, or already held by this node.
    /// @return (through `callback`) the token, or LeaseLost when another node holds it, or the
    ///         database error.
    void acquire(std::string resource, TimeUs now, Callback callback);

    /// Extends a lease this node holds. LeaseLost when it was taken meanwhile.
    void renew(const LeaseToken &token, TimeUs now, Callback callback);

    /// Hands the lease to node `to` in one atomic step. The callback receives the token of the new
    /// holder, to be delivered to it (it travels in the handoff commit).
    void transfer(const LeaseToken &token, NodeId to, TimeUs now, Callback callback);

    /// Gives the lease up. LeaseLost when it was not held any more.
    void release(const LeaseToken &token, std::function<void(Status)> callback = {});

    /// The precondition that makes a transaction valid only while `token` is current.
    [[nodiscard]] DbOp guard(const LeaseToken &token) const;
    [[nodiscard]] DbGuard writeBehindGuard(const LeaseToken &token) const;

    /// Writes (`table`, `key`) only if the lease is still held with `token`: LeaseLost otherwise.
    void guardedPut(const LeaseToken &token, std::string table, std::string key, std::vector<std::uint8_t> value,
                    std::function<void(Status)> callback);

    [[nodiscard]] NodeId self() const noexcept { return self_; }
    [[nodiscard]] const LeaseConfig &config() const noexcept { return config_; }
    [[nodiscard]] AsyncDbService &db() noexcept { return *db_; }

private:
    std::shared_ptr<AsyncDbService> db_;
    NodeId self_;
    LeaseConfig config_;
};

/// The leases of the persistent entities one SimNode simulates, and their durable state: the piece
/// that ties the database to the authority handoff of the server mesh.
///
///   own(entity)        acquire the lease when the node starts simulating a persistent entity
///   save(entity, ...)  write the entity through the write-behind cache, guarded by its lease
///   preCommit(...)     the handoff's durable step: final guarded write, then lease transfer; plug
///                      it into SimNodeCallbacks::preCommit
///   adopt(...)         the destination takes the transferred lease; plug it into onEntityAcquired
///
/// Single-threaded: used from the tick thread, like the SimNode it serves.
class EntityLeaseKeeper {
public:
    using PreCommitDone = std::function<void(Status status, std::vector<std::uint8_t> extra)>;

    EntityLeaseKeeper(std::shared_ptr<AsyncDbService> db, NodeId self, const LeaseConfig &config = {},
                      std::string entityTable = "cynodyr.entities");

    [[nodiscard]] static std::string keyOf(NetEntityId entity);
    [[nodiscard]] static std::vector<std::uint8_t> encodeEntity(const EntityData &data);
    [[nodiscard]] static bool decodeEntity(std::span<const std::uint8_t> blob, EntityData &data);

    /// Acquires the lease of `entity`. `done` receives LeaseLost when another node holds it.
    void own(NetEntityId entity, TimeUs now, std::function<void(Status)> done = {});
    [[nodiscard]] bool holds(NetEntityId entity) const { return tokens_.count(entity) != 0; }
    [[nodiscard]] const LeaseToken *tokenOf(NetEntityId entity) const;
    [[nodiscard]] std::size_t heldCount() const noexcept { return tokens_.size(); }

    /// Queues the entity's state for the next write-behind flush. PermissionDenied without the lease.
    /// While the lease is being renewed the state is held back and queued under the renewed lease;
    /// while it is being transferred (preCommit) the call is accepted and ignored, the handoff
    /// having already written the entity.
    Status save(NetEntityId entity, const EntityData &data);
    /// Writes the entity now, guarded by its lease: the durable form of save().
    void saveNow(NetEntityId entity, const EntityData &data, std::function<void(Status)> done);

    /// Renews every lease held. Call it a few times per lease duration. A lease found lost is
    /// dropped and reported through onLeaseLost. What save() queued so far is flushed first, under
    /// the lease it was queued with: renewing changes the fencing token.
    void renewAll(TimeUs now);
    std::function<void(NetEntityId entity)> onLeaseLost;

    /// The durable step of a handoff: writes `data` under the lease, then transfers the lease to
    /// node `to`. On success the lease is no longer held here and `extra` carries the new holder's
    /// token; on failure nothing changed and the handoff must be aborted.
    void preCommit(NetEntityId entity, NodeId to, const EntityData &data, TimeUs now, PreCommitDone done);

    /// The destination of a handoff takes the lease out of the commit's `extra`.
    /// @return false when `extra` holds no valid token for this node and entity.
    bool adopt(NetEntityId entity, std::span<const std::uint8_t> extra);

    /// Stops tracking `entity` and releases its lease (the entity was destroyed).
    void forget(NetEntityId entity);

    [[nodiscard]] DistributedLease &lease() noexcept { return lease_; }
    [[nodiscard]] const std::string &entityTable() const noexcept { return entityTable_; }

private:
    std::shared_ptr<AsyncDbService> db_;
    DistributedLease lease_;
    std::string entityTable_;
    std::unordered_map<NetEntityId, LeaseToken> tokens_;
    std::unordered_set<NetEntityId> renewing_;
    std::unordered_set<NetEntityId> transferring_;
    std::unordered_map<NetEntityId, std::vector<std::uint8_t>> deferred_; ///< save() during a renewal
    /// Shared with the asynchronous completions, which may outlive the keeper.
    std::shared_ptr<bool> alive_;
};

} // namespace cynodyr
