#pragma once

/// @file ChannelMap.h
/// The mapping of CyNodyr traffic onto CyTransport primitives: datagram channels 0..7 and the
/// protocol ids of the reliable streams. Both ends of a session share these constants; see
/// docs/WireProtocolOnCyTransport.md.

#include <CyTransport/Types.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace cynodyr {

/// Unreliable datagram channels (IPeerSession::sendDatagram).
enum class DatagramChannel : std::uint8_t {
    Input = 0,          ///< Client -> server: snapshot acks + redundant input frames.
    Snapshot = 1,       ///< Server -> client: world delta snapshots.
    Unreliable = 2,     ///< Both ways: clock sync pings, unreliable RPCs.
    AuthorityState = 3, ///< Peer -> host: state of the entities the peer has authority over.
    Reserved4 = 4,
    Reserved5 = 5,
    Reserved6 = 6,
    Keepalive = 7,      ///< SessionBridge liveness probes.
};
inline constexpr std::size_t kDatagramChannelCount = 8;

/// Reliable ordered streams (IPeerSession::openStream), one per kind and direction.
enum class StreamKind : std::uint8_t {
    Control = 0, ///< Join, authority, host migration. Realtime priority.
    Rpc = 1,     ///< Reliable RPCs. High priority.
    Mesh = 2,    ///< ReplicationLayer <-> SimNode synchronisation. Realtime priority.
    Bulk = 3,    ///< Initial state and large transfers. Background priority.
};
inline constexpr std::size_t kStreamKindCount = 4;

[[nodiscard]] constexpr std::string_view protocolIdOf(StreamKind kind) noexcept {
    switch (kind) {
    case StreamKind::Control: return "cynodyr/control/1.0";
    case StreamKind::Rpc: return "cynodyr/rpc/1.0";
    case StreamKind::Mesh: return "cynodyr/mesh/1.0";
    case StreamKind::Bulk: return "cynodyr/bulk/1.0";
    }
    return {};
}

[[nodiscard]] constexpr cytransport::StreamPriority priorityOf(StreamKind kind) noexcept {
    switch (kind) {
    case StreamKind::Control: return cytransport::StreamPriority::Realtime;
    case StreamKind::Rpc: return cytransport::StreamPriority::High;
    case StreamKind::Mesh: return cytransport::StreamPriority::Realtime;
    case StreamKind::Bulk: return cytransport::StreamPriority::Background;
    }
    return cytransport::StreamPriority::Normal;
}

/// First byte of a datagram on DatagramChannel::Unreliable.
enum class UnreliableMsg : std::uint8_t {
    Ping = 1,
    Pong = 2,
    Rpc = 3,
};

/// First byte of a message on StreamKind::Control.
enum class ControlMsg : std::uint8_t {
    JoinRequest = 1,
    JoinAccept = 2,
    JoinReject = 3,
    Kick = 4,
    // Peer-to-peer
    PeerDirectory = 10,
    SpawnRequest = 11,
    SpawnResult = 12,
    AuthorityRequest = 13,
    AuthorityResult = 14,
    DespawnRequest = 15,
    MigrationResult = 16,
};

/// First byte of a message on StreamKind::Mesh (ReplicationLayer <-> SimNode).
enum class MeshMsg : std::uint8_t {
    // SimNode -> ReplicationLayer
    NodeHello = 1,     ///< u32 nodeId
    EntityUpdate = 2,  ///< varU id | varU version | u8 full | entity delta
    EntityRemove = 3,  ///< varU id
    LoadReport = 4,    ///< varU authoritative entities | f64 tick milliseconds | u32 tick
    ClientRpc = 5,     ///< u32 client node | rpc frame
    MulticastRpc = 6,  ///< rpc frame
    // ReplicationLayer -> SimNode
    NodeWelcome = 20,  ///< u32 replication layer node | u16 tick rate
    Directory = 21,    ///< zone directory
    GhostUpsert = 22,  ///< varU id | varU version | u8 full | entity delta
    GhostRemove = 23,  ///< varU id
    ClientInput = 24,  ///< u32 client node | varU entity | varU input tick | bytes
    ServerRpc = 25,    ///< u32 client node | u8 reliable | rpc frame
    // Both ways, routed by the ReplicationLayer
    CrossNodeRpc = 40, ///< u32 origin node | rpc frame
    Handoff = 41,      ///< see AuthorityHandoff.h
};

/// First byte of a message on StreamKind::Bulk.
enum class BulkMsg : std::uint8_t {
    MigrationState = 1,
};

} // namespace cynodyr
