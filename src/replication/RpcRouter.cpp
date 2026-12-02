#include <cynodyr/replication/RpcRouter.h>
#include "Trace.h"

#include <utility>

namespace cynodyr {

namespace {
constexpr std::size_t kAbsoluteMaxArgs = 64 * 1024;
}

Status RpcRouter::bind(RpcKind kind, RpcId id, RpcHandler handler, const RpcPolicy &policy) {
    if (!handler || id == 0) {
        return ErrorCode::InvalidArgument;
    }
    const auto [it, inserted] = bindings_.emplace(key(kind, id), Binding{std::move(handler), policy});
    (void)it;
    return inserted ? Status{} : Status{ErrorCode::AlreadyExists};
}

void RpcRouter::unbind(RpcKind kind, RpcId id) { bindings_.erase(key(kind, id)); }

const RpcPolicy *RpcRouter::policyOf(RpcKind kind, RpcId id) const {
    const auto it = bindings_.find(key(kind, id));
    return it == bindings_.end() ? nullptr : &it->second.policy;
}

void RpcRouter::encode(ByteWriter &out, RpcKind kind, RpcId id, NetEntityId entity,
                       std::span<const std::uint8_t> args) {
    out.u8(static_cast<std::uint8_t>(kind));
    out.u32(id);
    out.varU(entity.value);
    out.bytes(args);
}

bool RpcRouter::decode(std::span<const std::uint8_t> frame, Call &call) {
    ByteReader in(frame);
    const std::uint8_t kind = in.u8();
    call.id = in.u32();
    call.entity = NetEntityId{in.varU()};
    call.args = in.bytes(kAbsoluteMaxArgs);
    if (!in.ok() || !in.atEnd() || kind < static_cast<std::uint8_t>(RpcKind::Server) ||
        kind > static_cast<std::uint8_t>(RpcKind::CrossNode) || call.id == 0) {
        return false;
    }
    call.kind = static_cast<RpcKind>(kind);
    return true;
}

Status RpcRouter::dispatch(const Call &call, RpcContext context) {
    CYNODYR_SCOPE("RpcRouter::dispatch");
    const auto it = bindings_.find(key(call.kind, call.id));
    if (it == bindings_.end()) {
        ++stats_.rejectedUnknown;
        return ErrorCode::NotFound;
    }
    const Binding &binding = it->second;
    if (call.args.size() > binding.policy.maxArgsSize) {
        ++stats_.rejectedTooLarge;
        return ErrorCode::TooLarge;
    }
    if (binding.policy.reliableOnly && !context.reliable) {
        ++stats_.rejectedUnreliable;
        return ErrorCode::PermissionDenied;
    }
    context.kind = call.kind;
    context.id = call.id;
    context.entity = call.entity;
    ByteReader args(call.args);
    // The handler may bind or unbind RPCs: keep it alive for the duration of the call.
    const RpcHandler handler = binding.handler;
    const Status status = handler(context, args);
    if (status) {
        ++stats_.executed;
        CYNODYR_COUNT(rpcsExecuted, 1);
    } else {
        ++stats_.handlerErrors;
        CYNODYR_LOG(Warning, "Rpc", "RPC handler returned an error");
    }
    return status;
}

} // namespace cynodyr
