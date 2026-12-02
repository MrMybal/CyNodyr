// Real library producers, the application's session, live data and the recorded trace.
#include <cynodyr/CyNodyr.h>
#include <CyInsightLib/Trace.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>

#include <chrono>
#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {
struct Capture : cyi::TraceVisitor {
    std::map<std::uint64_t, std::string> sites;
    std::map<std::string, std::uint32_t> scopeThreads;
    std::vector<std::string> counters;
    void Site(const cyi::SiteInfo &site) override { sites[site.id] = site.name; }
    void Event(const cyi::TraceEvent &event) override {
        if (event.kind == cyi::Kind::Scope) {
            scopeThreads[sites[event.site]] = event.thread;
        }
        if (event.kind == cyi::Kind::CounterAdd && event.value.AsSigned() > 0) {
            counters.push_back(sites[event.site]);
        }
    }
    bool hasCounter(const std::string &name) const {
        return std::find(counters.begin(), counters.end(), name) != counters.end();
    }
};
} // namespace

int main() {
    using namespace cynodyr;
    cyi::Session session;
    cyi::Config config;
    config.file = "cynodyr-integration.cytrace";
    config.background_thread = false;
    config.events_per_thread = 4096;
    std::string error;
    if (!session.Start(config, error)) {
        std::fprintf(stderr, "Trace start: %s\n", error.c_str());
        return 1;
    }
    bool replicated = false, saved = false, liveScopes = false;
    {
        CYI_THREAD_NAME("CyNodyr/IntegrationMain");
        CYI_SCOPE("CyNodyr/TraceIntegration");
        auto hub = cytransport::loopback::createLoopbackHub();
        const auto serverId = cytransport::loopback::makeLoopbackPeerId("trace-server");
        const auto clientId = cytransport::loopback::makeLoopbackPeerId("trace-client");
        auto serverBackend = cytransport::loopback::createLoopbackBackend(hub, serverId);
        auto clientBackend = cytransport::loopback::createLoopbackBackend(hub, clientId);
        auto server = GameServer::create(serverBackend).value();
        auto client = GameClient::create(clientBackend).value();
        (void)server->listen();
        (void)client->connect(serverId);
        EntityData data;
        data.authority = server->core().config().nodeId;
        data.flags = EntityFlags::AlwaysRelevant;
        data.state.position = {100.0, 200.0, 300.0};
        const auto entity = server->world().spawn(data).id;
        AsyncDbService db(std::make_shared<InMemoryDb>());
        db.putCas("demo", "entity", kNoVersion, {1, 2, 3},
                  [&](Result<std::uint64_t> result) { saved = result.ok(); });
        RpcRouter rpc;
        (void)rpc.bind(RpcKind::Server, rpcId("Trace.Ping"),
                       [](const RpcContext &, ByteReader &) { return Status{}; });
        RpcRouter::Call call{};
        call.kind = RpcKind::Server;
        call.id = rpcId("Trace.Ping");
        (void)rpc.dispatch(call, {});
        for (std::uint64_t frame = 0; frame < 500 && !(replicated && saved); ++frame) {
            CYI_FRAME_BEGIN(frame);
            const auto now = monotonicNowUs();
            server->tick(now);
            client->tick(now);
            db.pump(now);
            replicated = client->core().replicas().find(entity) != client->core().replicas().end();
            CYI_FRAME_END();
            session.Pump();
            liveScopes = liveScopes || !session.Read().latest_scopes.empty();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        db.shutdown(); // join producers before stopping the application's session
        db.pump(monotonicNowUs());
        client.reset();
        server.reset();
        clientBackend->shutdown();
        serverBackend->shutdown();
    }
    session.Pump();
    const auto live = session.Read();
    session.Stop();
    Capture capture;
    cyi::TraceSummary summary;
    if (!cyi::ReadTrace(config.file, capture, summary, error, false)) {
        std::fprintf(stderr, "Trace read: %s\n", error.c_str());
        return 1;
    }
    const auto &threads = capture.scopeThreads;
    const bool producers = threads.count("CyNodyr/GameServer::tick") &&
                           threads.count("CyNodyr/SnapshotSender::buildPacket") &&
                           threads.count("CyNodyr/AsyncDbService::BackendCall") &&
                           threads.count("CyNodyr/TraceIntegration") &&
                           threads.at("CyNodyr/AsyncDbService::BackendCall") !=
                               threads.at("CyNodyr/TraceIntegration");
    const bool metrics = capture.hasCounter("CyNodyr/Transport/DatagramsSent") &&
                         capture.hasCounter("CyNodyr/Database/Completed") &&
                         capture.hasCounter("CyNodyr/Rpc/Executed");
    const bool ok = replicated && saved && liveScopes && live.error.empty() && live.dropped == 0 &&
                    summary.complete && summary.dropped == 0 && producers && metrics;
    std::printf("CyNodyr trace: replicated=%d saved=%d live=%d producers=%d metrics=%d complete=%d\n",
                replicated, saved, liveScopes, producers, metrics, summary.complete);
    return ok ? 0 : 1;
}
