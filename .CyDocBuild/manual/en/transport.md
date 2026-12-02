---
id: transport
title: Transport and wire contract
description: Understand channels, ordered streams, framing, version checks and message bounds.
section: Reference
parent: architecture
order: 80
revision: 1
previous: persistence
next: architecture
---

## Bridge and channels {#channels}

`SessionBridge` is the only layer that calls CyTransport. It translates network callbacks
into queued `BridgeEvent` values delivered by `poll()` on the tick thread. Attach one bridge
per backend: the bridge registers the protocol handlers it owns.

| Datagram channel | Purpose |
| --- | --- |
| 0 — `Input` | Snapshot acknowledgements and redundant client inputs |
| 1 — `Snapshot` | Server-to-client entity updates |
| 2 — `Unreliable` | Clock ping/pong and unreliable RPCs |
| 3 — `AuthorityState` | State published by a peer's entity authority |
| 4–6 | Reserved |
| 7 — `Keepalive` | Bridge liveness probes |

The bridge works against the backend contract. The recorded regression targets are
`CyTransport::Loopback` and `CyTransport::Udp`. TLS has not been exercised for this release.
Encryption and authenticated transport identity are supplied by the selected backend;
application account authorization remains the game's responsibility.

## Ordered streams and hello {#streams}

Four stream kinds use the protocol IDs `cynodyr/control/1.0`, `cynodyr/rpc/1.0`,
`cynodyr/mesh/1.0` and `cynodyr/bulk/1.0`. They respectively carry control, reliable RPCs,
mesh coordination and bulk migration state. Each direction opens its outgoing stream lazily.
Ordering is guaranteed within a stream, not across streams or against datagrams.

Reliable messages have a little-endian `u32` length followed by the payload. The default
`SessionBridgeOptions::maxMessageSize` is 1 MiB. The hello includes the `CYND` magic,
wire revision **2** and application identity. A foreign application or incompatible revision
is rejected. The `/1.0` stream suffix stays unchanged in CyNodyr 0.2.

## Encoding and bounds {#encoding}

`ByteWriter` and `ByteReader` encode integers and IEEE-754 floats little-endian.
`varU` is unsigned LEB128; signed variable integers use Zigzag. Byte strings carry a
variable-length size. Peer IDs are 32 bytes; a world position contains three `f64` values
in centimetres. Readers must reject truncated, oversized or malformed data.

Keep entity deltas inside the transport datagram maximum (normally 1,200 bytes). Keep
RPC arguments within both the 64 KiB wire bound and the binding's policy. Increasing a
payload allocation limit does not enable datagram fragmentation.

The repository's `docs/WireProtocolOnCyTransport.md` is the detailed field-by-field reference.
Public constants are in `core/Version.h` and `transport/ChannelMap.h`. Use these declarations
when writing an interoperating component rather than deriving constants from examples.
