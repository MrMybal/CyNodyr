---
id: p2p
title: P2P and host migration
description: Share entity authority and restore a cooperative session after host loss.
section: Topologies
parent: overview
order: 50
revision: 1
previous: realtime
next: meshing
---

## Start a cooperative session {#session}

`PeerNode` implements a listen-server: one peer currently hosts the session while each entity
can have a different simulation authority. Create each peer with its own CyTransport backend,
listen on a reachable address and advertise that address to the other peers. The application
supplies the initial host's identity and address; rendezvous and NAT traversal are outside
CyNodyr's role.

The host runs a `ServerCore`; other peers run `ClientCore`. Bind RPC handlers in
`P2pCallbacks::onServerCreated` and `onClientCreated`. Migration replaces these cores and
calls those hooks again, so a binding made only once at startup would be lost.
`HostSession::hostPeerSession` and `joinPeerSession` offer the same role through a common facade.

## Distinguish owner and authority {#authority}

The owner identifies the peer whose controls are accepted. The authority identifies the peer
allowed to publish the entity's state. Use the P2P spawn and transfer requests to coordinate
changes through the host. A non-transferable entity refuses an authority transfer.

Only mutate what the local peer has authority over. When a peer leaves, its authoritative
entities are reassigned by the session. Use departure callbacks for game-specific cleanup;
the callback runs after the authority changes have been applied.

## Recover after host loss {#migration}

Peers maintain a directory and sessions to potential successors. After host loss, surviving
peers choose the earliest eligible joiner. The successor promotes replicas into its server
world, preserves participant and entity IDs, and merges migration state from rejoining peers.
Versions are advanced so old packets cannot supersede the promoted state.

Continue driving `tick(now)` during migration. Observe readiness and session-authority changes;
game code must tolerate a temporary interruption and a new underlying core. Do not equate
being host with having authority over every entity.

## Design limits {#limits}

P2P replicates every entity to every peer; it is intended for small cooperative sessions.
It is a listen-server design rather than a fully symmetric consensus protocol. A last-moment
despawn known only to a dead host can be lost. There is also a recorded intermittent host
election failure under heavy CPU load; validate the game's recovery policy before deployment.
See [troubleshooting](doc:troubleshooting#limits).

`examples/P2pHostMigrationDemo.cpp` demonstrates entity authority and a host transition.
For a persistent world with several simulation processes, use [server meshing](doc:meshing).
