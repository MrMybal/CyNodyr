---
id: meshing
title: Server meshing
description: Split a world into zones and move entity authority without reconnecting clients.
section: Topologies
parent: overview
order: 60
revision: 1
previous: p2p
next: persistence
---

## Assemble the mesh {#setup}

One `ReplicationLayer` accepts clients on a client backend and connects simulation processes
on a separate mesh backend. Each `SimNode` simulates its authoritative entities and holds
read-only ghosts from neighboring zones. Clients use ordinary `GameClient` connections.

```diagram
{"type":"flow","title":"Client and simulation connections","description":"Clients stay attached to the replication layer while simulation authority changes between nodes.","nodes":[{"id":"clients","label":"GameClient","x":0,"y":60},{"id":"layer","label":"ReplicationLayer","x":240,"y":60},{"id":"a","label":"SimNode A","x":500,"y":0},{"id":"b","label":"SimNode B","x":500,"y":140}],"edges":[{"from":"clients","to":"layer","label":"Client session"},{"from":"layer","to":"a","label":"Mesh session"},{"from":"layer","to":"b","label":"Mesh session"}]}
```

Give every SimNode a unique ID from 1 to `0xFFFF`, excluding the layer ID (default `0xFFFF`).
Clients receive IDs from `0x10000` by default. Wait for nodes to register before assigning
zones in `ZoneDirectory`. Zone bounds are `cyskalyr::DAabb` values in centimetres, with
half-open membership so a boundary belongs to one zone.

`SimNode::spawn` creates an entity authoritative on that node. Assign the player's `owner`
and tell the layer which entity it controls. Drive the layer and each node on its tick thread.
In each node's simulation callback, modify only entities for which `isAuthoritative(id)` is true.

## Ghosts and authority handoff {#handoff}

The default ghost margin is 20,000 cm and its release margin 25,000 cm. Ghosts provide nearby
state across a boundary; they do not grant simulation authority. Route operations on remote
entities with `CrossNodeRpc` rather than modifying ghosts.

When an entity crosses deeply enough into another zone, `AuthorityHandoff` prepares the
destination and commits the transfer in two phases. The layer coordinates routing and versions.
The client retains its session and entity ID. Optional durable hooks let the application flush
state and transfer a [database lease](doc:persistence#leases) before committing.
Failure and timeout paths return authority to a valid source when possible.

## Split, merge and recover {#operations}

`DynamicSplitter` can split overloaded zones and merge them as load falls. Its default minimum
zone extent is 5,000 cm. It counts entities, not only players; tune its policy to the simulation
cost rather than assuming entity count always predicts load.

When a node is lost, the layer reports `onNodeLost`. The application edits zones and calls
`adoptOrphans`; recovery is not automatic. Adopted state is the last state uploaded by the lost
node. If durable ownership is used, reacquire leases after expiry before saving. Handle late
handoff failures the same way when the destination already received the lease.

There is one replication layer per mesh and no built-in failover for that layer. A dead node
can leave stale state, and ghosts do not replace a durable store. See
`examples/DynamicServerMeshingDemo.cpp` for the setup pattern and
[troubleshooting](doc:troubleshooting#limits) for operational constraints.
