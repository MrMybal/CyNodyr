#pragma once

/// @file RpcRouter.h
/// Typed remote procedure calls. An RPC is identified by the hash of its name (rpcId("Weapon.Fire"))
/// and optionally targets an entity.
///
///   ServerRpc     client -> server. Never trusted: rate limited per PeerId, bounded, and when the
///                 policy says so executed only if the sender owns the target entity.
///   ClientRpc     server -> one client.
///   MulticastRpc  server -> every client for which the target entity is relevant.
///   CrossNodeRpc  SimNode -> the SimNode that has authority over the target entity (server mesh).
///
/// Reliable calls travel on the "cynodyr/rpc/1.0" stream, unreliable ones as datagrams on
/// DatagramChannel::Unreliable. RpcRouter owns the bindings and the frame format; the topology
/// layers decide who may call what.

#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <unordered_map>

namespace cynodyr {

enum class RpcKind : std::uint8_t {
    Server = 1,
    Client = 2,
    Multicast = 3,
    CrossNode = 4,
};

struct RpcContext {
    RpcKind kind{RpcKind::Server};
    RpcId id{0};
    NetEntityId entity{};       ///< Target entity; invalid for a global call.
    PeerId senderPeer{};        ///< Transport identity of the caller (null for CrossNode relayed calls).
    NodeId senderNode{kInvalidNode};
    bool reliable{true};
    TimeUs now{0};
};

/// Runs on the tick thread. A non-Ok status counts as a rejected call.
using RpcHandler = std::function<Status(const RpcContext &context, ByteReader &args)>;

struct RpcPolicy {
    std::size_t maxArgsSize{1024}; ///< Longer argument blobs are refused before the handler runs.
    bool requireOwnership{false};  ///< ServerRpc: the caller must own the target entity.
    bool reliableOnly{false};      ///< Refuse the call when it arrives as a datagram.
    double cost{1.0};              ///< Tokens charged to the caller's rate limiter.
};

struct RpcStats {
    std::uint64_t executed{0};
    std::uint64_t rejectedUnknown{0};
    std::uint64_t rejectedMalformed{0};
    std::uint64_t rejectedTooLarge{0};
    std::uint64_t rejectedPermission{0};
    std::uint64_t rejectedRateLimited{0};
    std::uint64_t rejectedUnreliable{0};
    std::uint64_t handlerErrors{0};
};

class RpcRouter {
public:
    struct Call {
        RpcKind kind{RpcKind::Server};
        RpcId id{0};
        NetEntityId entity{};
        std::span<const std::uint8_t> args{};
    };

    /// Binds the handler of (`kind`, `id`). @return AlreadyExists when it is bound.
    Status bind(RpcKind kind, RpcId id, RpcHandler handler, const RpcPolicy &policy = {});
    void unbind(RpcKind kind, RpcId id);
    [[nodiscard]] const RpcPolicy *policyOf(RpcKind kind, RpcId id) const;
    [[nodiscard]] bool bound(RpcKind kind, RpcId id) const { return policyOf(kind, id) != nullptr; }

    /// Frame: u8 kind | u32 id | varU entity | varU length | args.
    static void encode(ByteWriter &out, RpcKind kind, RpcId id, NetEntityId entity,
                       std::span<const std::uint8_t> args);
    /// Parses a frame; `call.args` points into `frame`. Absolute bound on the arguments: 64 KiB.
    [[nodiscard]] static bool decode(std::span<const std::uint8_t> frame, Call &call);

    /// Checks the policy bounds and runs the handler. Authorisation (rate limit, ownership) is done
    /// by the caller, which then records the outcome with the reject*() helpers.
    Status dispatch(const Call &call, RpcContext context);

    [[nodiscard]] RpcStats &stats() noexcept { return stats_; }
    [[nodiscard]] const RpcStats &stats() const noexcept { return stats_; }

private:
    struct Binding {
        RpcHandler handler;
        RpcPolicy policy;
    };
    [[nodiscard]] static std::uint64_t key(RpcKind kind, RpcId id) noexcept {
        return (static_cast<std::uint64_t>(kind) << 32) | id;
    }
    std::unordered_map<std::uint64_t, Binding> bindings_;
    RpcStats stats_;
};

} // namespace cynodyr
