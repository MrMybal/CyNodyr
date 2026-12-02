#include <cynodyr/meshing/AuthorityHandoff.h>
#include "Trace.h"

#include <cynodyr/replication/SnapshotCodec.h>

#include <algorithm>
#include <utility>

namespace cynodyr {

namespace {
const EntityData &emptyEntity() {
    static const EntityData empty{};
    return empty;
}
} // namespace

void HandoffHeader::write(ByteWriter &out) const {
    out.u8(static_cast<std::uint8_t>(type));
    out.u64(handoffId);
    out.varU(entity.value);
    out.u32(from);
    out.u32(to);
}

bool HandoffHeader::read(ByteReader &in, HandoffHeader &header) {
    const std::uint8_t type = in.u8();
    header.handoffId = in.u64();
    header.entity = NetEntityId{in.varU()};
    header.from = in.u32();
    header.to = in.u32();
    if (!in.ok() || type < static_cast<std::uint8_t>(HandoffMsg::Prepare) ||
        type > static_cast<std::uint8_t>(HandoffMsg::Abort) || !header.entity.valid() ||
        header.from == kInvalidNode || header.to == kInvalidNode || header.from == header.to) {
        return false;
    }
    header.type = static_cast<HandoffMsg>(type);
    return true;
}

AuthorityHandoff::AuthorityHandoff(NodeId self, const HandoffConfig &config, Hooks hooks)
    : self_(self), config_(config), hooks_(std::move(hooks)),
      completions_(std::make_shared<std::vector<Completion>>()) {}

void AuthorityHandoff::sendSimple(HandoffMsg type, std::uint64_t id, NetEntityId entity, NodeId from, NodeId to) {
    ByteWriter message(32);
    HandoffHeader{type, id, entity, from, to}.write(message);
    if (hooks_.send) {
        hooks_.send(message.view());
    }
}

Status AuthorityHandoff::begin(NetEntityId entity, NodeId to, TimeUs now) {
    CYNODYR_SCOPE("AuthorityHandoff::begin");
    if (!entity.valid() || to == kInvalidNode || to == self_) {
        return ErrorCode::InvalidArgument;
    }
    if (outgoing_.count(entity) != 0) {
        return ErrorCode::AlreadyExists;
    }
    if (outgoing_.size() >= config_.maxConcurrent) {
        return ErrorCode::Unavailable;
    }
    Outgoing &handoff = outgoing_[entity];
    handoff.id = (static_cast<std::uint64_t>(self_) << 40) | nextId_++;
    handoff.to = to;
    handoff.phase = Phase::Preparing;
    handoff.startedUs = handoff.phaseSinceUs = now;
    ++stats_.started;
    CYNODYR_EVENT("Handoff/Started");
    sendSimple(HandoffMsg::Prepare, handoff.id, entity, self_, to);
    return {};
}

void AuthorityHandoff::abort(NetEntityId entity, bool notifyPeer) {
    CYNODYR_SCOPE("AuthorityHandoff::abort");
    const auto it = outgoing_.find(entity);
    if (it == outgoing_.end() || it->second.phase == Phase::Committed) {
        return; // past the point of no return: the destination owns the entity
    }
    const Outgoing handoff = it->second;
    outgoing_.erase(it);
    ++stats_.aborted;
    CYNODYR_EVENT("Handoff/Aborted");
    if (notifyPeer) {
        // Also tells the ReplicationLayer to resume routing the entity's traffic here.
        sendSimple(HandoffMsg::Abort, handoff.id, entity, self_, handoff.to);
    }
    if (hooks_.finished) {
        hooks_.finished(entity, handoff.to, false);
    }
}

void AuthorityHandoff::commit(NetEntityId entity, TimeUs now) {
    CYNODYR_SCOPE("AuthorityHandoff::commit");
    const auto it = outgoing_.find(entity);
    if (it == outgoing_.end()) {
        return;
    }
    Outgoing &handoff = it->second;
    EntityData data;
    std::uint32_t version = 0;
    if (!hooks_.release || !hooks_.release(entity, handoff.to, data, version)) {
        abort(entity, true); // the entity was destroyed, or is no longer ours to give
        return;
    }
    // From here on this node no longer simulates the entity.
    ByteWriter message(256);
    HandoffHeader{HandoffMsg::Commit, handoff.id, entity, self_, handoff.to}.write(message);
    message.u32(version);
    ByteWriter body;
    snapshot::encodeEntity(emptyEntity(), data, defaultNetSerializer(), body);
    message.bytes(body.view());
    message.bytes(handoff.extra);
    handoff.phase = Phase::Committed;
    handoff.phaseSinceUs = now;
    ++stats_.committed;
    if (hooks_.send) {
        hooks_.send(message.view());
    }
}

void AuthorityHandoff::onMessage(std::span<const std::uint8_t> message, TimeUs now) {
    CYNODYR_SCOPE("AuthorityHandoff::onMessage");
    ByteReader in(message);
    HandoffHeader header;
    if (!HandoffHeader::read(in, header)) {
        return;
    }
    switch (header.type) {
    // --- Destination role --------------------------------------------------------------------------
    case HandoffMsg::Prepare: {
        if (header.to != self_) {
            return;
        }
        const bool accepted = !hooks_.accept || hooks_.accept(header.entity, header.from);
        if (!accepted) {
            ++stats_.refused;
            sendSimple(HandoffMsg::PrepareNack, header.handoffId, header.entity, header.from, header.to);
            return;
        }
        incoming_[header.entity] = {header.handoffId, header.from, now};
        sendSimple(HandoffMsg::PrepareAck, header.handoffId, header.entity, header.from, header.to);
        return;
    }
    case HandoffMsg::Commit: {
        if (header.to != self_) {
            return;
        }
        const std::uint32_t version = in.u32();
        const auto body = in.bytes(config_.maxEntitySize);
        const auto extra = in.bytes(config_.maxEntitySize);
        EntityData data;
        ByteReader bodyReader(body);
        if (!in.ok() || !snapshot::decodeEntity(emptyEntity(), bodyReader, defaultNetSerializer(),
                                                config_.maxEntitySize, data)) {
            return; // a peer node never sends this; nothing sane can be done with it
        }
        // The source has already let go: the entity must land here, reserved or not.
        incoming_.erase(header.entity);
        // A commit of this node's own handoff coming back means the destination vanished: the
        // router returned the entity to its sender. Take it back; the handoff is void.
        if (const auto own = outgoing_.find(header.entity);
            own != outgoing_.end() && own->second.id == header.handoffId) {
            const NodeId intended = own->second.to;
            outgoing_.erase(own);
            ++stats_.aborted;
            data.authority = self_;
            if (hooks_.acquire) {
                hooks_.acquire(header.entity, header.from, data, version, extra);
            }
            if (hooks_.finished) {
                hooks_.finished(header.entity, intended, false);
            }
            return;
        }
        data.authority = self_;
        ++stats_.acquired;
        if (hooks_.acquire) {
            hooks_.acquire(header.entity, header.from, data, version, extra);
        }
        sendSimple(HandoffMsg::CommitAck, header.handoffId, header.entity, header.from, header.to);
        return;
    }
    case HandoffMsg::Abort: {
        const auto it = incoming_.find(header.entity);
        if (it != incoming_.end() && it->second.id == header.handoffId) {
            incoming_.erase(it);
        }
        return;
    }
    // --- Source role -------------------------------------------------------------------------------
    case HandoffMsg::PrepareAck: {
        const auto it = outgoing_.find(header.entity);
        if (it == outgoing_.end() || it->second.id != header.handoffId || it->second.phase != Phase::Preparing) {
            return;
        }
        Outgoing &handoff = it->second;
        handoff.phaseSinceUs = now;
        if (!hooks_.preCommit) {
            handoff.phase = Phase::ReadyToCommit;
            commit(header.entity, now);
            return;
        }
        handoff.phase = Phase::PreCommit;
        // The hook may complete now or ticks later; either way update() applies the outcome.
        std::weak_ptr<std::vector<Completion>> weak = completions_;
        const NetEntityId entity = header.entity;
        const std::uint64_t id = handoff.id;
        hooks_.preCommit(entity, handoff.to, [weak, entity, id](Status status, std::vector<std::uint8_t> extra) {
            if (const auto completions = weak.lock()) {
                completions->push_back({entity, id, status, std::move(extra)});
            }
        });
        return;
    }
    case HandoffMsg::PrepareNack: {
        const auto it = outgoing_.find(header.entity);
        // Valid at any point before the commit: the destination refused, or was lost meanwhile.
        if (it != outgoing_.end() && it->second.id == header.handoffId && it->second.phase != Phase::Committed) {
            abort(header.entity, true);
        }
        return;
    }
    case HandoffMsg::CommitAck: {
        const auto it = outgoing_.find(header.entity);
        if (it == outgoing_.end() || it->second.id != header.handoffId || it->second.phase != Phase::Committed) {
            return;
        }
        const Outgoing handoff = it->second;
        outgoing_.erase(it);
        ++stats_.completed;
        stats_.lastLatencyMs = static_cast<double>(now - handoff.startedUs) / 1000.0;
        stats_.worstLatencyMs = std::max(stats_.worstLatencyMs, stats_.lastLatencyMs);
        stats_.totalLatencyMs += stats_.lastLatencyMs;
        if (hooks_.finished) {
            hooks_.finished(header.entity, handoff.to, true);
        }
        return;
    }
    }
}

void AuthorityHandoff::update(TimeUs now) {
    CYNODYR_SCOPE("AuthorityHandoff::update");
    // Outcomes of the preCommit hooks.
    std::vector<Completion> completions;
    completions.swap(*completions_);
    for (Completion &completion : completions) {
        const auto it = outgoing_.find(completion.entity);
        if (it == outgoing_.end() || it->second.id != completion.id || it->second.phase != Phase::PreCommit) {
            continue; // the handoff timed out or was aborted meanwhile
        }
        if (!completion.status) {
            abort(completion.entity, true);
            continue;
        }
        it->second.extra = std::move(completion.extra);
        it->second.phase = Phase::ReadyToCommit;
        commit(completion.entity, now);
    }
    // Timeouts.
    std::vector<NetEntityId> expired;
    for (const auto &[entity, handoff] : outgoing_) {
        const TimeUs waited = now - handoff.phaseSinceUs;
        if ((handoff.phase == Phase::Preparing && waited > config_.prepareTimeoutUs) ||
            (handoff.phase == Phase::PreCommit && config_.preCommitTimeoutUs > 0 &&
             waited > config_.preCommitTimeoutUs)) {
            expired.push_back(entity);
        }
    }
    for (const NetEntityId entity : expired) {
        abort(entity, true);
    }
    // A commit nobody acknowledges: the entity left this node either way; stop tracking it.
    for (auto it = outgoing_.begin(); it != outgoing_.end();) {
        if (it->second.phase == Phase::Committed && now - it->second.phaseSinceUs > config_.commitAckTimeoutUs) {
            const NetEntityId entity = it->first;
            const NodeId to = it->second.to;
            it = outgoing_.erase(it);
            if (hooks_.finished) {
                hooks_.finished(entity, to, true);
            }
        } else {
            ++it;
        }
    }
    for (auto it = incoming_.begin(); it != incoming_.end();) {
        it = now - it->second.sinceUs > config_.reservationTimeoutUs ? incoming_.erase(it) : std::next(it);
    }
}

} // namespace cynodyr
