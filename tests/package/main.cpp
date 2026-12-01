// Built against the installed package only (no access to the source tree): one server, one client,
// one replicated entity, over CyTransport::Loopback.

#include <cynodyr/CyNodyr.h>

#include <CyTransport/Loopback/LoopbackBackend.hpp>

#include <chrono>
#include <cstdio>
#include <thread>

int main() {
    using namespace cynodyr;
    auto hub = cytransport::loopback::createLoopbackHub();
    const PeerId serverId = cytransport::loopback::makeLoopbackPeerId("server");
    auto serverBackend = cytransport::loopback::createLoopbackBackend(hub, serverId);
    auto clientBackend =
        cytransport::loopback::createLoopbackBackend(hub, cytransport::loopback::makeLoopbackPeerId("client"));

    auto server = HostSession::startServer(serverBackend).value();
    auto client = HostSession::connectClient(clientBackend, serverId).value();

    EntityData data;
    data.typeId = typeId("PackageCheck");
    data.flags = EntityFlags::AlwaysRelevant;
    data.authority = server->localNode();
    data.state.position = {1.0e9, 300.0, 200.0}; // 10^4 km away, in centimetres
    const NetEntityId id = server->server()->world().spawn(data).id;

    bool replicated = false;
    for (int i = 0; i < 600 && !replicated; ++i) {
        const TimeUs now = monotonicNowUs();
        server->tick(now);
        client->tick(now);
        EntityData seen;
        replicated = client->getEntity(id, seen) && seen.state.position == data.state.position;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::printf("CyNodyr %s on CyTransport: entity %s\n", std::string(kVersionString).c_str(),
                replicated ? "replicated" : "NOT replicated");
    client.reset();
    server.reset();
    clientBackend->shutdown();
    serverBackend->shutdown();
    return replicated ? 0 : 1;
}
