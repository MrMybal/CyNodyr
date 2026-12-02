---
id: client-server
title: Connect a client and server
description: Create an endpoint, assign an avatar and run a fixed simulation timestep.
section: Integration
parent: overview
order: 20
revision: 1
previous: quickstart
next: replication
---

## Create and drive the endpoints {#endpoints}

Include `<cynodyr/CyNodyr.h>`. Pass an initialized
`std::shared_ptr<cytransport::ITransportBackend>` to `GameServer::create` or `GameClient::create`.
Check the `Result` before accessing its value, then check `listen()` or `connect()`.
The transport provides the remote `PeerId` and address; CyNodyr does not discover servers.

The following server setup assumes `backend` was created by the application's CyTransport code:

```cpp
using namespace cynodyr;
auto created = GameServer::create(backend);
if (!created) { /* report created.code() */ return; }
auto server = std::move(created).value();
if (!server->listen("0.0.0.0:22100")) { /* report failure */ return; }

server->core().callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
    EntityData avatar;
    avatar.typeId = typeId("Avatar");
    avatar.owner = node;
    avatar.authority = server->core().config().nodeId;
    const NetEntityId id = server->world().spawn(avatar).id;
    server->core().setViewEntity(peer, id);
};
```

Use `onJoinRequest` to validate the join payload before admission. Account authentication belongs
to the application. Bind `onClientLeft` to release application-owned resources.

## Keep a fixed timestep {#timestep}

Drive the server at `ServerConfig::tickRate` (60 by default). For each fixed simulation step,
call `server->tick(monotonicNowUs(), simulate)`. That call starts the tick, receives bridge
events, invokes `simulate(Tick)`, and replicates the resulting world. When a frame stalls,
run the fixed steps needed to catch up. The server tick count is its clock; dropping steps
makes the client clock estimate, interpolation and rewind inconsistent.

Drive `GameClient::tick(now)` regularly on its owning thread. The client maintains replicas,
sends inputs and acknowledgements, and estimates server time. Its callbacks `onSpawn`,
`onUpdate` and `onDespawn` are the integration points for a rendering or ECS world.

## Send inputs and apply state {#inputs}

Sample controls once per simulation step. Encode compact deterministic bytes and call
`ClientCore::pushInput(inputTick, bytes)` with a strictly increasing input tick. The default
maximum input size is 256 bytes. On the server, `onInput` receives each delivered input once
and in increasing order. Validate the bytes, apply the simulation, and use
`EntityWorld::mutate` to update the avatar and its `lastInputTick` together.

`EntityState` holds position, rotation, velocity and an opaque payload. Your application maps
that payload to its components. Prefer `setState` when unchanged values should avoid a version
bump. An entity's ID survives a handoff or host migration; never serialize a local ECS handle
as though another machine could use it.

For immediate local response add [prediction and reconciliation](doc:realtime). For interest
rules and message bounds continue with [replication and RPCs](doc:replication).
