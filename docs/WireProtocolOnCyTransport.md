# Wire protocol on CyTransport

This document is the byte-level reference of what CyNodyr sends, and of how each kind of traffic is
mapped onto the two CyTransport primitives: unreliable datagrams on numbered channels
(`IPeerSession::sendDatagram`) and reliable ordered byte streams identified by a protocol id
(`IPeerSession::openStream`). The constants are in `transport/ChannelMap.h` and `core/Version.h`;
the formats are defined by the encoders in `src/`. Both ends of a session must run the same
`kWireProtocolVersion` (currently 2). For the surrounding design see
[Architecture.md](Architecture.md).

## Primitive encodings

All formats are written with `ByteWriter` and read with `ByteReader` (`core/NetSerializer.h`).

| Notation | Encoding |
|----------|----------|
| `u8`, `u16`, `u32`, `u64`, `i64` | Fixed width, little-endian |
| `f32`, `f64` | IEEE-754 bit pattern, little-endian |
| `varU` | Unsigned LEB128, 1 to 10 bytes |
| `varI` | Zigzag, then `varU` |
| `bytes` | `varU` length, then that many raw bytes |
| `str` | Same as `bytes`, the content being text |
| `peerId` | 32 raw bytes (`PeerId::kSize`) |
| `vec3d` | Three `f64`: x, y, z |
| `entityId` | `varU` of `NetEntityId::value` |

A reader rejects any frame in which a read runs past the end, a bounded field exceeds its bound, or
(where stated) bytes remain after the last field.

## Mapping onto CyTransport

| CyNodyr operation | CyTransport call |
|-------------------|------------------|
| `SessionBridge::create` | `registerProtocolHandler` for the four protocol ids, `addSessionObserver` |
| `SessionBridge::listen` | `ITransportBackend::listen` |
| `SessionBridge::connect` | `ITransportBackend::connect` with `ConnectOptions{peer, address, timeout}` (default timeout 5 s) |
| `SessionBridge::sendDatagram` | `IPeerSession::sendDatagram(channel, payload)` |
| `SessionBridge::sendMessage` | `IPeerSession::openStream(protocolIdOf(kind), priorityOf(kind))` on first use, then `IStream::send` of one frame |
| `SessionBridge::maxDatagramSize`, `metrics` | `IPeerSession::maxDatagramSize`, `IPeerSession::metrics` |
| `SessionBridge::disconnect`, `shutdown` | `IPeerSession::close`; `shutdown` also calls `unregisterProtocolHandler` |

When a session opens, the bridge installs a datagram handler on each of the 8 channels. One bridge
can be attached to a backend: a second `create` fails with `AlreadyExists` because the protocol ids
are already registered.

### Datagram channels (`DatagramChannel`)

| Channel | Name | Direction | Content |
|---------|------|-----------|---------|
| 0 | `Input` | client → server | Client frame: snapshot acknowledgement + redundant inputs |
| 1 | `Snapshot` | server → client | Snapshot packet |
| 2 | `Unreliable` | both | `UnreliableMsg`: clock ping, pong, unreliable RPC |
| 3 | `AuthorityState` | peer → host | State of the entities the sender has authority over |
| 4–6 | `Reserved4`..`Reserved6` | — | Unused; received datagrams are ignored |
| 7 | `Keepalive` | both | Bridge liveness probe, never delivered above the bridge |

### Reliable streams (`StreamKind`)

| Kind | Protocol id | `StreamPriority` | Content |
|------|-------------|------------------|---------|
| `Control` | `cynodyr/control/1.0` | `Realtime` | Bridge hello, then `ControlMsg` messages |
| `Rpc` | `cynodyr/rpc/1.0` | `High` | Reliable RPC frames |
| `Mesh` | `cynodyr/mesh/1.0` | `Realtime` | `MeshMsg` messages between `ReplicationLayer` and `SimNode` |
| `Bulk` | `cynodyr/bulk/1.0` | `Background` | `BulkMsg` messages (host migration state) |

Each side opens its own outgoing stream of a kind the first time it sends on it, and only writes to
it; what it receives arrives on the stream the remote side opened. A session therefore carries up
to four streams in each direction. Messages on one stream are ordered; messages on different
streams are not ordered against each other. If an outgoing stream is closed with
`ProtocolNotSupported` or `StreamReset`, the remote side does not speak the protocol: the session
is dropped with `NotSupported` and counted in `BridgeStats::protocolViolations`.

## Bridge framing, hello and liveness

**Frame.** Every message on a stream is one frame:

| Field | Type | Notes |
|-------|------|-------|
| length | `u32` | Payload size; must not exceed `SessionBridgeOptions::maxMessageSize` (default 1 MiB) |
| payload | raw | `length` bytes |

An inbound frame longer than `maxMessageSize` closes the session (`Malformed`).

**Backpressure.** When `IStream::send` returns `BufferFull` the frame is kept in a per-stream
backlog and sent again from `poll()`. `sendMessage` still returns `Ok`; it returns `BufferFull`
only when the backlog would exceed `maxPendingSendBytes` (default 8 MiB).

**Hello.** The first frame each side sends on its `Control` stream:

| Field | Type | Value |
|-------|------|-------|
| magic | `u32` | `kWireMagic` = `0x444E5943` (the bytes `C Y N D`) |
| version | `u16` | `kWireProtocolVersion` = 2 (revision 1, CyNodyr 0.1, had the same layout with positions in metres) |
| appId | `u32` | `SessionBridgeOptions::appId`; both ends must use the same value |

The frame must be exactly these 10 bytes. A session is reported `Connected` when the remote hello
was received and matches; otherwise it is closed and counted as a protocol violation. Until then
nothing flows above the bridge: datagrams are dropped, and messages that arrive on other streams
before the hello (streams are not ordered against each other) are held, up to 512 of them, and
delivered right after `Connected`.

**Keepalive.** When nothing was sent to a peer for `keepAliveIntervalUs` (default 250 ms; 0
disables), `poll()` sends a one-byte datagram (`0x00`) on channel 7. Any datagram or frame received
refreshes the peer's liveness.

**Timeouts.** `poll()` drops a session with `Timeout` in two cases:

- *Hello timeout*: the remote hello did not arrive within `helloTimeoutUs` (default 10 s) of the
  session opening.
- *Silence timeout*: nothing was received for `peerTimeoutUs` (default 10 s; 0 disables) — **but
  only once at least one packet was received on that session.**

The second rule exists because a transport session opens on the accepting side before the
connecting side has received the handshake response. If the accepting side applied a short silence
timeout to a session that has not spoken yet, it could close it while the connecting side is still
retrying a handshake that nobody answers any more. So a session that has never been heard is only
subject to the (longer) hello timeout; the short silence timeout starts with the first packet. This
matters for P2P, where `P2pConfig::bridge` sets a 50 ms keepalive and a 500 ms silence timeout to
detect host loss quickly.

**Events.** A session that ends after `Connected` produces `Disconnected` with a reason; an
outgoing connection that never reached `Connected` produces `ConnectFailed`; an incoming one that
never did produces nothing. A local `disconnect()` produces no event. A new transport session with
a `PeerId` that already has one replaces it.

## Snapshot packet (channel `Snapshot`)

| Field | Type | Notes |
|-------|------|-------|
| kind | `u8` | `kSnapshotPacketKind` = 1 |
| seq | `varU` | Packet sequence number, starting at 1, per receiver |
| serverTick | `u32` | Tick at which the packet was built |
| lastInputTick | `varU` | Newest input tick the server received from this client |
| despawnCount | `varU` | At most `SnapshotLimits::maxDespawnsPerPacket` (64) |
| despawns | `despawnCount` × `entityId` | Entities the receiver must drop |
| updates | repeated until the end of the datagram | See below |

Each update:

| Field | Type | Notes |
|-------|------|-------|
| entity | `entityId` | Must be valid (non-zero) |
| version | `varU` | Version carried; never 0 |
| baselineVersion | `varU` | Version the delta applies to; 0 means a full state |
| length | `varU` | Size of the delta that follows |
| delta | raw | Entity delta, `length` bytes |

Receiver rules (`SnapshotReceiver::onPacket`): a packet whose `seq` is not greater than the last
applied one is ignored (late or duplicated). An update whose version is not newer than the replica
is skipped (except right after `SnapshotReceiver::resetStream()`, when a new host takes over and
its copy is accepted whatever its version). An update whose baseline the receiver no longer holds (its history
of `SnapshotLimits::maxHistory` versions overflowed) is skipped and the entity is reported as a
nack. Because the report itself travels in an unreliable datagram, the receiver repeats it in every
acknowledgement until a full state of that entity (or its despawn) arrives. Any structural error
makes the whole packet `Malformed`.

On a nack the sender forgets the entity's baseline, schedules a full state at once, and records the
current sequence number for that entity: acknowledgements of packets sent before that point no
longer confirm a baseline for it, since the receiver did not apply what they carried. The repeated
reports that arrive while that full state is in flight find no baseline left and change nothing;
if the full state is lost, the ordinary resend timer sends it again.

### Entity delta

A delta lists the fields of `EntityData` that differ from a baseline. A *full state* is a delta
against a default-constructed `EntityData` (so fields that still have their default value, such as
an identity rotation or `layerMask` 1, are not sent). The same encoding is reused for mesh uploads,
ghosts, handoff commits, P2P spawn requests and migration state, and for persisted entities.

First byte: the field mask.

| Bit | Field group | Encoding when the bit is set |
|-----|-------------|------------------------------|
| 0 | `state.position.x` | coordinate (below) |
| 1 | `state.position.y` | coordinate |
| 2 | `state.position.z` | coordinate |
| 3 | `state.rotation` | 4 × `f32`: x, y, z, w |
| 4 | `state.velocity` | 3 × `f32`: x, y, z |
| 5 | `state.payload` | `INetSerializer::encodeDelta` output (below for the built-in codec) |
| 6 | meta | `u32` typeId, `varU` owner, `varU` authority, `varU` flags, `varU` layerMask |
| 7 | `lastInputTick` | `varU` |

The groups follow the mask in this order: meta, lastInputTick, position x, y, z, rotation,
velocity, payload. The payload is framed by the *current* `typeId`, which travels in the same delta
when it changed.

**Coordinate.** A `double` coordinate is sent as the XOR of its 64-bit pattern with the baseline's,
keeping only the low bytes that are not zero:

| Field | Type | Notes |
|-------|------|-------|
| count | `u8` | 0 to 8 |
| diff | `count` bytes | Low bytes of `bits(baseline) XOR bits(current)`, least significant first |

Coordinates are centimetres (CySkalyr's unit). A move of a few metres at 10^4 km (10^9 cm) leaves the sign, the exponent and the top of the mantissa
unchanged, so only a few low bytes are non-zero. The encoding is lossless: the receiver rebuilds
the exact `double`.

**Payload (built-in `XorDeltaSerializer`).**

| Field | Type | Notes |
|-------|------|-------|
| size | `varU` | Size of the current payload; at most the receiver's limit (`SnapshotLimits::maxPayloadSize`, 4096, for snapshots) |
| runs | repeated until `size` bytes are covered | `varU` zeroRun, `varU` literalLength, `literalLength` bytes |

`zeroRun` bytes are identical to the baseline; the literal bytes are `current XOR baseline`. A
baseline shorter than the payload is treated as padded with zeroes.

## Acknowledgement and client frame (channel `Input`)

The client frame, sent by `ClientCore::update` every tick:

| Field | Type | Notes |
|-------|------|-------|
| kind | `u8` | 1 |
| rttMs | `varU` | Client's smoothed round-trip estimate, at most 60000 |
| ackSeq | `varU` | Sequence of the newest snapshot packet applied; 0 when none |
| ackBits | `u32` | Bit `n-1` set: packet `ackSeq - n` was applied (n = 1..32) |
| nackCount | `varU` | At most 64 |
| nacks | `nackCount` × `entityId` | Entities whose baseline the receiver lacks; repeated in every frame until a full state arrives |
| inputCount | `varU` | At most `ServerConfig::maxInputsPerFrame` (32) |
| inputs | `inputCount` × (`varU` tick, `bytes` input) | Oldest first; each input at most `ServerConfig::maxInputSize` (256) |

The server treats an `ackSeq` it never sent as malformed. A packet more than 32 sequence numbers
behind `ackSeq` that was not acknowledged is considered lost, as is anything pushed out of the
sender's window (`SnapshotLimits::maxInFlightPackets`, 96): what it carried becomes due again
immediately. Inputs are redundant: every frame repeats the newest unacknowledged inputs (see
[PredictionRollbackAndRewind.md](PredictionRollbackAndRewind.md)); the server delivers each tick
once and ignores ticks not greater than the last one delivered.

## Channel `Unreliable`

First byte: `UnreliableMsg`.

| Value | Name | Body |
|-------|------|------|
| 1 | `Ping` | `u32` seq, `i64` client send time (µs) |
| 2 | `Pong` | `u32` seq, `i64` client send time (echoed), `i64` server time (µs) |
| 3 | `Rpc` | One RPC frame |

## RPC frame

Used on the `Rpc` stream (reliable), after `UnreliableMsg::Rpc` (unreliable) and inside mesh
messages.

| Field | Type | Notes |
|-------|------|-------|
| kind | `u8` | `RpcKind`: 1 `Server`, 2 `Client`, 3 `Multicast`, 4 `CrossNode` |
| id | `u32` | `rpcId("Name")`; never 0 |
| entity | `entityId` | Target entity, 0 for a global call |
| args | `bytes` | At most 64 KiB; then bounded by `RpcPolicy::maxArgsSize` of the binding (default 1024) |

Nothing may follow `args`. A client may only send kind `Server`; a client only accepts kinds
`Client` and `Multicast`.

## Channel `AuthorityState`

Accepted only when `ServerConfig::allowClientAuthority` is true (otherwise a violation).

| Field | Type | Notes |
|-------|------|-------|
| kind | `u8` | 1 |
| count | `varU` | At most 64 |
| states | `count` × (`entityId`, state) | |

A state is: `vec3d` position, 4 × `f32` rotation (x, y, z, w), 3 × `f32` velocity, `bytes` payload.
There is no acknowledgement message: the sender repeats a state until the replicated entity it
receives back matches it.

## `Control` stream messages

First byte: `ControlMsg`. The hello described above always precedes them.

| Value | Name | Direction | Body |
|-------|------|-----------|------|
| 1 | `JoinRequest` | client → server | `u32` requested node (0 = let the server choose), `bytes` join payload (at most `ServerConfig::maxJoinPayload`, 1024) |
| 2 | `JoinAccept` | server → client | `u32` client node, `u32` server node, `u16` tick rate, `u32` server tick |
| 3 | `JoinReject` | server → client | `u8` `ErrorCode` (`Unavailable`: full; `PermissionDenied`: refused by `onJoinRequest`) |
| 4 | `Kick` | server → client | `u8` `ErrorCode` |
| 10 | `PeerDirectory` | host → peers | `u32` epoch, `u32` host node, `varU` count, `count` × (`u32` node, `peerId`, `str` address, `u32` joinOrder) |
| 11 | `SpawnRequest` | peer → host | `u32` request id, `bytes` entity (full state) |
| 12 | `SpawnResult` | host → peer | `u32` request id, `entityId` (0 when refused) |
| 13 | `AuthorityRequest` | peer → host | `entityId` |
| 14 | `AuthorityResult` | host → peer | `entityId`, `u8` granted |
| 15 | `DespawnRequest` | peer → host | `entityId` |
| 16 | `MigrationResult` | host → peer | `u32` epoch, `varU` count, `count` × `entityId` (every entity that exists now) |

After a `JoinReject` or a `Kick` the server keeps the session open for about two seconds so that
the notice can cross a lossy link, then closes it. In a P2P session the join payload is one `str`:
the address the joining peer advertises (at most 256 bytes).

## `Bulk` stream messages

First byte: `BulkMsg`.

| Value | Name | Body |
|-------|------|------|
| 1 | `MigrationState` | `u32` epoch, `u8` last (1 on the final chunk), `varU` count (at most 128), `count` × (`entityId`, `varU` version, `bytes` entity full state) |

See [P2pAndHostMigration.md](P2pAndHostMigration.md) for how the new host merges it. On a server,
each message received on the `Bulk` stream is charged to its own rate limiter
(`ServerConfig::bulkLimit`).

## `Mesh` stream messages

First byte: `MeshMsg`. See [ServerMeshing.md](ServerMeshing.md).

| Value | Name | Direction | Body |
|-------|------|-----------|------|
| 1 | `NodeHello` | node → layer | `u32` node id |
| 2 | `EntityUpdate` | node → layer | `entityId`, `varU` version, `u8` full, entity delta (against the last upload, or a full state) |
| 3 | `EntityRemove` | node → layer | `entityId` |
| 4 | `LoadReport` | node → layer | `varU` authoritative entity count, `f64` smoothed tick time (ms), `u32` tick |
| 5 | `ClientRpc` | node → layer | `u32` client node, RPC frame |
| 6 | `MulticastRpc` | node → layer | RPC frame |
| 20 | `NodeWelcome` | layer → node | `u32` layer node id, `u16` tick rate |
| 21 | `Directory` | layer → node | Zone directory (below) |
| 22 | `GhostUpsert` | layer → node | `entityId`, `varU` version, `u8` full, entity delta |
| 23 | `GhostRemove` | layer → node | `entityId` |
| 24 | `ClientInput` | layer → node | `u32` client node, `entityId`, `varU` input tick, `bytes` input |
| 25 | `ServerRpc` | layer → node | `u32` client node, `u8` reliable, RPC frame |
| 40 | `CrossNodeRpc` | both, routed by the layer | `u32` origin node, RPC frame |
| 41 | `Handoff` | both, routed by the layer | Handoff message (below) |

The layer does not trust the origin a node writes in `CrossNodeRpc`: when it forwards the call it
rewrites the field with the node the session belongs to.

**Zone directory.** `u64` version, `u32` next zone id, `varU` count, then per zone: `u32` id,
`u32` node, `u32` parent, `vec3d` min, `vec3d` max.

## Handoff messages (`meshing/AuthorityHandoff.h`)

Every handoff message starts with the same header:

| Field | Type | Notes |
|-------|------|-------|
| type | `u8` | `HandoffMsg`: 1 `Prepare`, 2 `PrepareAck`, 3 `PrepareNack`, 4 `Commit`, 5 `CommitAck`, 6 `Abort` |
| handoffId | `u64` | Chosen by the source: its node id in the high bits, a counter in the low 40 bits |
| entity | `entityId` | Must be valid |
| from | `u32` | Source node; never 0 |
| to | `u32` | Destination node; never 0, different from `from` |

`Prepare`, `Commit` and `Abort` travel from the source to the destination; `PrepareAck`,
`PrepareNack` and `CommitAck` travel back (`HandoffHeader::recipient()`). The layer only forwards a
message whose sender is the node it claims to speak for. Only `Commit` has a body after the header:

| Field | Type | Notes |
|-------|------|-------|
| version | `u32` | Version of the entity on the source |
| entity | `bytes` | Full state, at most `HandoffConfig::maxEntitySize` (16 KiB) |
| extra | `bytes` | Opaque data from the source's `preCommit` hook, same bound |

The layer itself emits handoff messages in three situations:

- a `PrepareNack` to the source, when it refuses a `Prepare` or when the destination of a pending
  handoff is lost;
- a bounced `Commit`, when a `Commit` arrives for a destination that is gone (or for a handoff the
  layer already cancelled): the same body, with a header whose `from` is the vanished destination
  and whose `to` is the source. A node that receives a `Commit` carrying the id of its own outgoing
  handoff takes the entity back;
- a `Commit` with `handoffId` 0, `from` set to a lost node and an empty `extra`, sent by
  `ReplicationLayer::adoptOrphans` to hand an orphaned entity to a surviving node from its last
  uploaded state.

When the database layer is plugged in, `extra` is a lease token: `str` resource, `u32` holder,
`u64` epoch, `u64` version, `i64` expiry (µs). See
[ServerDatabasePersistence.md](ServerDatabasePersistence.md).

## Limits that follow from the format

- A snapshot update must fit in one datagram: `min(IPeerSession::maxDatagramSize(),
  ServerConfig::maxSnapshotBytes)` (default 1200 bytes) including the packet header. There is no
  fragmentation; an entity whose delta is larger than that is never sent to clients.
- A client frame, an authority state datagram and an unreliable RPC must fit in
  `maxDatagramSize()`. Snapshots, client frames, clock pings and authority states are not sent at
  all while the transport reports a datagram size below 64 bytes.
- `Tick` is a `u32` compared without wrap-around handling.
- The protocol has no negotiation: a hello with a different magic, version or `appId` ends the
  session.
