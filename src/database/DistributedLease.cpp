#include <cynodyr/database/DistributedLease.h>
#include "Trace.h"

#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/replication/SnapshotCodec.h>

#include <cstdio>
#include <utility>

namespace cynodyr {

namespace {

constexpr std::size_t kMaxResourceLength = 256;
constexpr std::size_t kMaxEntityBlob = 64 * 1024;

struct LeaseRecord {
    NodeId holder{kInvalidNode};
    std::uint64_t epoch{0};
    TimeUs expiresAtUs{0};
};

[[nodiscard]] std::vector<std::uint8_t> encodeRecord(const LeaseRecord &record) {
    ByteWriter out(24);
    out.u32(record.holder);
    out.u64(record.epoch);
    out.i64(record.expiresAtUs);
    return out.take();
}

[[nodiscard]] bool decodeRecord(std::span<const std::uint8_t> bytes, LeaseRecord &record) {
    ByteReader in(bytes);
    record.holder = in.u32();
    record.epoch = in.u64();
    record.expiresAtUs = in.i64();
    return in.ok() && in.atEnd() && record.holder != kInvalidNode;
}

const EntityData &emptyEntity() {
    static const EntityData empty{};
    return empty;
}

} // namespace

void LeaseToken::write(ByteWriter &out) const {
    out.str(resource);
    out.u32(holder);
    out.u64(epoch);
    out.u64(version);
    out.i64(expiresAtUs);
}

bool LeaseToken::read(ByteReader &in, LeaseToken &token) {
    token.resource = in.str(kMaxResourceLength);
    token.holder = in.u32();
    token.epoch = in.u64();
    token.version = in.u64();
    token.expiresAtUs = in.i64();
    return in.ok() && token.valid();
}

// ---------------------------------------------------------------------------------------------------
// DistributedLease
// ---------------------------------------------------------------------------------------------------

DistributedLease::DistributedLease(std::shared_ptr<AsyncDbService> db, NodeId self, const LeaseConfig &config)
    : db_(std::move(db)), self_(self), config_(config) {}

namespace {

/// Writes the lease record with a compare-and-set. Captures nothing of the DistributedLease that
/// asked for it: the completion may run after that object is gone.
void storeLease(AsyncDbService &db, const LeaseConfig &config, std::string resource, std::uint64_t expectedVersion,
                NodeId holder, std::uint64_t epoch, TimeUs now, DistributedLease::Callback callback) {
    LeaseToken token;
    token.resource = resource;
    token.holder = holder;
    token.epoch = epoch;
    token.expiresAtUs = now + config.durationUs;
    db.putCas(
        config.table, std::move(resource), expectedVersion, encodeRecord({holder, epoch, token.expiresAtUs}),
        [token, callback = std::move(callback)](Result<std::uint64_t> written) mutable {
            if (!callback) {
                return;
            }
            if (!written) {
                // Someone else changed the lease first: by definition it is not ours.
                callback(written.code() == ErrorCode::VersionConflict ? ErrorCode::LeaseLost : written.code());
                return;
            }
            token.version = written.value();
            callback(std::move(token));
        },
        DbPriority::High);
}

} // namespace

void DistributedLease::acquire(std::string resource, TimeUs now, Callback callback) {
    CYNODYR_SCOPE("DistributedLease::acquire");
    db_->get(
        config_.table, resource,
        [db = db_, config = config_, self = self_, resource, now,
         callback = std::move(callback)](Result<DbRecord> found) mutable {
            if (!found && found.code() != ErrorCode::NotFound) {
                if (callback) {
                    callback(found.code());
                }
                return;
            }
            if (!found) {
                storeLease(*db, config, std::move(resource), kNoVersion, self, 1, now, std::move(callback));
                return;
            }
            LeaseRecord record;
            if (!decodeRecord(found->value, record)) {
                if (callback) {
                    callback(ErrorCode::Corrupted);
                }
                return;
            }
            if (record.holder != self && record.expiresAtUs > now) {
                if (callback) {
                    callback(ErrorCode::LeaseLost); // held, and not expired, by another node
                }
                return;
            }
            // Ours already, or abandoned: take it. A new holder means a new epoch.
            const std::uint64_t epoch = record.holder == self ? record.epoch : record.epoch + 1;
            storeLease(*db, config, std::move(resource), found->version, self, epoch, now, std::move(callback));
        },
        DbPriority::High);
}

void DistributedLease::renew(const LeaseToken &token, TimeUs now, Callback callback) {
    CYNODYR_SCOPE("DistributedLease::renew");
    storeLease(*db_, config_, token.resource, token.version, token.holder, token.epoch, now, std::move(callback));
}

void DistributedLease::transfer(const LeaseToken &token, NodeId to, TimeUs now, Callback callback) {
    CYNODYR_SCOPE("DistributedLease::transfer");
    storeLease(*db_, config_, token.resource, token.version, to, token.epoch + 1, now, std::move(callback));
}

void DistributedLease::release(const LeaseToken &token, std::function<void(Status)> callback) {
    db_->del(
        config_.table, token.resource, token.version,
        [callback = std::move(callback)](Status status) {
            if (callback) {
                callback(status.code() == ErrorCode::VersionConflict || status.code() == ErrorCode::NotFound
                             ? Status{ErrorCode::LeaseLost}
                             : status);
            }
        },
        DbPriority::High);
}

DbOp DistributedLease::guard(const LeaseToken &token) const {
    return DbOp::check(config_.table, token.resource, token.version);
}

DbGuard DistributedLease::writeBehindGuard(const LeaseToken &token) const {
    return DbGuard{config_.table, token.resource, token.version};
}

void DistributedLease::guardedPut(const LeaseToken &token, std::string table, std::string key,
                                  std::vector<std::uint8_t> value, std::function<void(Status)> callback) {
    std::vector<DbOp> ops;
    ops.push_back(guard(token));
    ops.push_back(DbOp::put(std::move(table), std::move(key), kAnyVersion, std::move(value)));
    db_->batchTransaction(
        std::move(ops),
        [callback = std::move(callback)](Status status, std::size_t failedIndex) {
            if (callback) {
                // Index 0 is the guard: the lease record is not the one the writer holds.
                callback(status.code() == ErrorCode::VersionConflict && failedIndex == 0 ? Status{ErrorCode::LeaseLost}
                                                                                         : status);
            }
        },
        DbPriority::High);
}

// ---------------------------------------------------------------------------------------------------
// EntityLeaseKeeper
// ---------------------------------------------------------------------------------------------------

EntityLeaseKeeper::EntityLeaseKeeper(std::shared_ptr<AsyncDbService> db, NodeId self, const LeaseConfig &config,
                                     std::string entityTable)
    : db_(db), lease_(std::move(db), self, config), entityTable_(std::move(entityTable)),
      alive_(std::make_shared<bool>(true)) {}

std::string EntityLeaseKeeper::keyOf(NetEntityId entity) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "entity/%016llx", static_cast<unsigned long long>(entity.value));
    return buffer;
}

std::vector<std::uint8_t> EntityLeaseKeeper::encodeEntity(const EntityData &data) {
    ByteWriter out(128);
    snapshot::encodeEntity(emptyEntity(), data, defaultNetSerializer(), out);
    return out.take();
}

bool EntityLeaseKeeper::decodeEntity(std::span<const std::uint8_t> blob, EntityData &data) {
    ByteReader in(blob);
    return snapshot::decodeEntity(emptyEntity(), in, defaultNetSerializer(), kMaxEntityBlob, data) && in.atEnd();
}

const LeaseToken *EntityLeaseKeeper::tokenOf(NetEntityId entity) const {
    const auto it = tokens_.find(entity);
    return it == tokens_.end() ? nullptr : &it->second;
}

void EntityLeaseKeeper::own(NetEntityId entity, TimeUs now, std::function<void(Status)> done) {
    std::weak_ptr<bool> alive = alive_;
    lease_.acquire(keyOf(entity), now, [this, alive, entity, done = std::move(done)](Result<LeaseToken> token) {
        if (alive.expired()) {
            return;
        }
        if (token) {
            tokens_[entity] = std::move(token).value();
        }
        if (done) {
            done(token.status());
        }
    });
}

Status EntityLeaseKeeper::save(NetEntityId entity, const EntityData &data) {
    const auto it = tokens_.find(entity);
    if (it == tokens_.end()) {
        return ErrorCode::PermissionDenied;
    }
    if (transferring_.count(entity) != 0) {
        return {}; // the handoff wrote the entity; its next owner saves it from now on
    }
    if (renewing_.count(entity) != 0) {
        deferred_[entity] = encodeEntity(data); // queued once the renewed token is known
        return {};
    }
    db_->writeBehind(entityTable_, keyOf(entity), encodeEntity(data), lease_.writeBehindGuard(it->second));
    return {};
}

void EntityLeaseKeeper::saveNow(NetEntityId entity, const EntityData &data, std::function<void(Status)> done) {
    const auto it = tokens_.find(entity);
    if (it == tokens_.end()) {
        if (done) {
            done(Status{ErrorCode::PermissionDenied});
        }
        return;
    }
    lease_.guardedPut(it->second, entityTable_, keyOf(entity), encodeEntity(data), std::move(done));
}

void EntityLeaseKeeper::renewAll(TimeUs now) {
    if (tokens_.empty()) {
        return;
    }
    // Renewing changes the fencing token. What is already queued carries the current one: it is
    // written first (same priority as the renewals, so strictly before them).
    db_->flush({}, DbPriority::High);
    std::weak_ptr<bool> alive = alive_;
    for (const auto &[entity, token] : tokens_) {
        if (transferring_.count(entity) != 0 || !renewing_.insert(entity).second) {
            continue;
        }
        const NetEntityId id = entity;
        const std::uint64_t version = token.version;
        lease_.renew(token, now, [this, alive, id, version](Result<LeaseToken> renewed) {
            if (alive.expired()) {
                return;
            }
            renewing_.erase(id);
            std::vector<std::uint8_t> held;
            if (const auto pending = deferred_.find(id); pending != deferred_.end()) {
                held = std::move(pending->second);
                deferred_.erase(pending);
            }
            const auto it = tokens_.find(id);
            if (it == tokens_.end() || it->second.version != version) {
                return; // transferred or re-acquired meanwhile: this answer is about an older token
            }
            if (renewed) {
                it->second = std::move(renewed).value();
            } else if (renewed.code() == ErrorCode::LeaseLost) {
                tokens_.erase(it);
                if (onLeaseLost) {
                    onLeaseLost(id);
                }
                return;
            }
            if (!held.empty()) {
                db_->writeBehind(entityTable_, keyOf(id), std::move(held), lease_.writeBehindGuard(it->second));
            }
        });
    }
}

void EntityLeaseKeeper::preCommit(NetEntityId entity, NodeId to, const EntityData &data, TimeUs now,
                                  PreCommitDone done) {
    const auto it = tokens_.find(entity);
    if (it == tokens_.end() || renewing_.count(entity) != 0 || transferring_.count(entity) != 0) {
        // No lease, or its token is changing right now: the handoff is retried a moment later.
        done(Status{it == tokens_.end() ? ErrorCode::LeaseLost : ErrorCode::Unavailable}, {});
        return;
    }
    const LeaseToken token = it->second;
    transferring_.insert(entity);
    deferred_.erase(entity);
    std::weak_ptr<bool> alive = alive_;
    // 0. Whatever save() queued is written under the lease it was queued with.
    db_->flush({}, DbPriority::High);
    // 1. The entity's state, written while the lease is still ours.
    lease_.guardedPut(
        token, entityTable_, keyOf(entity), encodeEntity(data),
        [this, alive, entity, to, now, token, done = std::move(done)](Status saved) mutable {
            if (alive.expired()) {
                return;
            }
            if (!saved) {
                transferring_.erase(entity);
                done(saved, {});
                return;
            }
            // 2. The lease changes hands in one write: no instant at which it is free.
            lease_.transfer(token, to, now,
                            [this, alive, entity, token, done = std::move(done)](Result<LeaseToken> transferred) mutable {
                                if (alive.expired()) {
                                    return;
                                }
                                transferring_.erase(entity);
                                if (!transferred) {
                                    done(transferred.status(), {});
                                    return;
                                }
                                const auto held = tokens_.find(entity);
                                if (held != tokens_.end() && held->second.version == token.version) {
                                    tokens_.erase(held); // this node can no longer write the entity
                                }
                                ByteWriter extra(64);
                                transferred->write(extra);
                                done(Status{}, extra.take());
                            });
        });
}

bool EntityLeaseKeeper::adopt(NetEntityId entity, std::span<const std::uint8_t> extra) {
    ByteReader in(extra);
    LeaseToken token;
    if (!LeaseToken::read(in, token) || token.holder != lease_.self() || token.resource != keyOf(entity)) {
        return false;
    }
    tokens_[entity] = std::move(token);
    return true;
}

void EntityLeaseKeeper::forget(NetEntityId entity) {
    const auto it = tokens_.find(entity);
    if (it == tokens_.end()) {
        return;
    }
    lease_.release(it->second);
    tokens_.erase(it);
    renewing_.erase(entity);
    transferring_.erase(entity);
    deferred_.erase(entity);
}

} // namespace cynodyr
