// A server mesh: one ReplicationLayer, three SimNodes (one idle), one client.
// A crowd overloads a node: its zone is split onto the idle node; the crowd leaves: merged back.
// The client stays connected to the layer the whole time.
//
//   CyNodyrDynamicServerMeshingDemo [--udp]

#include "ExampleCommon.h"

#include <vector>

using namespace cynodyr;

int main(int argc, char **argv) {
    cynodyr::support::TraceSession trace;
    example::Network network(argc, argv);
    example::Endpoint layerClients = network.make("layer-clients", example::link(30.0, 5.0, 0.02));
    example::Endpoint layerMesh = network.make("layer-mesh"); // datacentre link
    ReplicationLayerConfig layerConfig;
    layerConfig.splitter.enabled = true;
    layerConfig.splitter.splitEntityThreshold = 120;
    layerConfig.splitter.mergeEntityThreshold = 60;
    layerConfig.splitter.sustainUs = 300'000;
    layerConfig.splitter.cooldownUs = 800'000;
    auto layer = ReplicationLayer::create(layerClients.backend, layerMesh.backend, layerConfig).value();
    (void)layer->listenClients(layerClients.listenSpec());
    (void)layer->listenMesh(layerMesh.listenSpec());
    layer->callbacks.onZonesChanged = [&](const SplitDecision &decision) {
        if (decision.kind == SplitDecision::Kind::Split) {
            std::printf("layer: zone %u split at %c = %.0f m, upper half given to node %u\n", decision.zone,
                        "xyz"[decision.axis], decision.coordinate / 100.0, decision.targetNode); // cm -> m
        } else {
            std::printf("layer: zone %u merged back, node %u is idle again\n", decision.zone, decision.targetNode);
        }
    };

    struct Node {
        example::Endpoint end;
        std::unique_ptr<SimNode> sim;
    };
    std::vector<Node> nodes(3);
    for (NodeId id = 1; id <= 3; ++id) {
        Node &node = nodes[id - 1];
        node.end = network.make("node" + std::to_string(id));
        SimNodeConfig config;
        config.nodeId = id;
        node.sim = SimNode::create(node.end.backend, config).value();
        (void)node.sim->connect(layerMesh.id, layerMesh.address());
    }
    example::Endpoint clientEnd = network.make("client", example::link(30.0, 5.0, 0.02));
    auto client = GameClient::create(clientEnd.backend).value();
    bool disconnected = false;
    int despawns = 0;
    client->core().callbacks.onDisconnected = [&](ErrorCode) { disconnected = true; };
    client->core().callbacks.onDespawn = [&](NetEntityId) { ++despawns; };
    layer->callbacks.onClientJoined = [&](const PeerId &peer, NodeId) {
        layer->clients().setView(peer, {100'000.0, 50'000.0, 0.0}); // a spectator above the border (x = 1 km)
    };

    const auto step = [&](TimeUs now) {
        layer->tick(now);
        for (Node &node : nodes) {
            node.sim->tick(now);
        }
        client->tick(now);
    };
    const auto report = [&](const char *when) {
        std::printf("%-28s node 1: %3zu   node 2: %3zu   node 3: %3zu   zones: %zu   client sees %zu\n", when,
                    nodes[0].sim->authoritativeCount(), nodes[1].sim->authoritativeCount(),
                    nodes[2].sim->authoritativeCount(), layer->zones().zones().size(), client->core().replicas().size());
    };

    example::runUntil(10'000, step, [&] { return layer->nodes().size() == 3; });
    // Two 1 km x 1 km zones, 1 km tall (cm, +Z up), side by side along X.
    (void)layer->addZone({{0, 0, -50'000}, {100'000, 100'000, 50'000}}, 1);
    (void)layer->addZone({{100'000, 0, -50'000}, {200'000, 100'000, 50'000}}, 2);
    (void)client->connect(layerClients.id, layerClients.address());
    example::runUntil(10'000, step, [&] { return client->core().joined(); });
    report("two zones, two nodes:");

    std::vector<NetEntityId> crowd;
    for (int i = 0; i < 240; ++i) {
        EntityData npc;
        npc.typeId = typeId("Npc");
        npc.state.position = {2'000.0 + 400.0 * i, 10'000.0 + 300.0 * i, 0.0};
        crowd.push_back(nodes[0].sim->spawn(npc).id);
    }
    std::printf("\n240 entities arrive in the zone of node 1\n");
    example::runUntil(20'000, step, [&] {
        return layer->stats().splits == 1 && nodes[0].sim->handoff().outgoingCount() == 0 &&
               nodes[2].sim->authoritativeCount() >= 100 && client->core().replicas().size() == 240;
    });
    report("after the split:");
    std::printf("handoffs: %llu, none aborted: %s; client despawns so far: %d\n",
                static_cast<unsigned long long>(layer->stats().handoffsCommitted),
                layer->stats().handoffsAborted == 0 ? "yes" : "NO", despawns);

    std::printf("\nthe crowd leaves\n");
    std::size_t kept = 0;
    for (const NetEntityId id : crowd) {
        for (Node &node : nodes) {
            if (node.sim->isAuthoritative(id) && ++kept > 30) {
                node.sim->destroy(id);
            }
        }
    }
    example::runUntil(20'000, step, [&] {
        return layer->stats().merges == 1 && nodes[2].sim->authoritativeCount() == 0 &&
               client->core().replicas().size() == 30;
    });
    report("after the merge:");
    std::printf("client was disconnected: %s\n", disconnected ? "YES" : "never");

    const bool ok = layer->stats().splits == 1 && layer->stats().merges == 1 && !disconnected &&
                    nodes[0].sim->authoritativeCount() == 30;
    client.reset();
    for (Node &node : nodes) {
        node.sim.reset();
        node.end.shutdown();
    }
    layer.reset();
    clientEnd.shutdown();
    layerClients.shutdown();
    layerMesh.shutdown();
    return ok ? 0 : 1;
}
