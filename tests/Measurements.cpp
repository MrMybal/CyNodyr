// Measurements (not a pass/fail test): the cost of the hot paths, on this machine, in this build.
//
//   CyNodyrMeasurements            runs everything
//   CyNodyrMeasurements interest   only the measurements whose name contains "interest"
//
// Figures are printed, never asserted: they depend on the hardware. docs/Validation.md records a
// reference run.

#include "TestHarness.h"
#include "TestNet.h"

#include <cynodyr/CyNodyr.h>

#include <cyskalyr/random/Distributions.h>
#include <cysokl/types/Random.h>

#include <algorithm>
#include <filesystem>
#include <numeric>

using namespace cynodyr;

namespace {

double msSince(std::int64_t startUs) { return static_cast<double>(cytest::nowUs() - startUs) / 1000.0; }

std::vector<std::uint8_t> blob(std::size_t size, std::uint8_t fill) { return std::vector<std::uint8_t>(size, fill); }

} // namespace

/// 50 000 entities, 500 observers: the per-tick cost of interest management alone.
CY_TEST(interest_graph_500_clients_50k_entities) {
    constexpr int kEntities = 50'000;
    constexpr int kClients = 500;
    cysokl::Pcg32 rng{42};
    // A 20 km x 20 km world (in centimetres), 10^7 m from the origin: Large World Coordinates all the way.
    const cyskalyr::DVec3 origin{1.0e9, 1.0e9, 0.0};
    const auto along = [&] { return cyskalyr::uniform<double>(rng, 0.0, 2'000'000.0); }; // 20 km
    const auto height = [&] { return cyskalyr::uniform<double>(rng, 0.0, 20'000.0); };   // 200 m
    const auto drift = [&] { return cyskalyr::uniform<double>(rng, -300.0, 300.0); };    // 3 m per tick

    EntityWorld world(1);
    std::vector<NetEntityId> ids;
    ids.reserve(kEntities);
    for (int i = 0; i < kEntities; ++i) {
        EntityData data;
        data.state.position = origin + cyskalyr::DVec3{along(), along(), height()};
        ids.push_back(world.spawn(data).id);
    }
    std::vector<Observer> observers(kClients);
    for (Observer &observer : observers) {
        observer.position = origin + cyskalyr::DVec3{along(), along(), 200.0};
    }

    InterestGraph graph; // default tiers: 60 Hz within 6'000 cm (60 m) down to 1 Hz at 400'000 cm (4 km)
    std::int64_t start = cytest::nowUs();
    graph.syncFrom(world);
    const double buildMs = msSince(start);

    std::vector<Relevance> relevant;
    std::vector<double> syncMs;
    std::vector<double> queryMs;
    std::size_t relevantTotal = 0;
    for (int tick = 0; tick < 30; ++tick) {
        for (int i = 0; i < kEntities; i += 4) { // a quarter of the world moves every tick
            world.mutate(ids[static_cast<std::size_t>(i)], [&](EntityData &d) {
                d.state.position.x += drift();
                d.state.position.y += drift();
            });
        }
        start = cytest::nowUs();
        graph.syncFrom(world);
        syncMs.push_back(msSince(start));
        start = cytest::nowUs();
        relevantTotal = 0;
        for (const Observer &observer : observers) {
            relevant.clear();
            graph.query(observer, relevant);
            relevantTotal += relevant.size();
        }
        queryMs.push_back(msSince(start));
    }
    std::sort(syncMs.begin(), syncMs.end());
    std::sort(queryMs.begin(), queryMs.end());
    std::printf("    build %.1f ms; per tick: sync %.2f ms (median), %d queries %.2f ms (median) = %.1f us/client; "
                "%.0f relevant entities per client, %zu occupied cells\n",
                buildMs, syncMs[syncMs.size() / 2], kClients, queryMs[queryMs.size() / 2],
                queryMs[queryMs.size() / 2] * 1000.0 / kClients, static_cast<double>(relevantTotal) / kClients,
                graph.cellCount());
    std::printf("    tick budget at 60 Hz is 16.67 ms; ServerCore refreshes each client's interest every %u ticks\n",
                ServerConfig{}.interestRefreshTicks);
}

/// The cost of building one client's snapshot packets out of a dense neighbourhood.
CY_TEST(snapshot_delta_encoding) {
    EntityWorld world(1);
    std::vector<NetEntityId> ids;
    std::vector<Relevance> relevant;
    for (int i = 0; i < 2000; ++i) {
        EntityData data;
        data.typeId = 7;
        data.state.position = {1.0e9 + i * 50.0, 1.0e9 - i * 25.0, 1'000.0};
        data.state.payload = blob(32, 0x11);
        const NetEntityId id = world.spawn(data).id;
        ids.push_back(id);
        relevant.push_back({id, 1'000.0, 60.0}); // 10 m away, 60 Hz
    }
    SnapshotSender sender;
    SnapshotReceiver receiver;
    sender.setRelevant(relevant, 1.0);
    ByteWriter packet;
    ByteWriter ack;
    std::size_t bytes = 0;
    std::size_t packets = 0;
    TimeUs now = 0;
    const auto drain = [&] {
        for (;;) {
            sender.beginTick(1.0 / 60.0);
            if (!sender.buildPacket(world, 1, 0, now, 1200, 1200, packet)) {
                break;
            }
            bytes += packet.size();
            ++packets;
            SnapshotHeader header;
            SnapshotReceiver::Changes changes;
            (void)receiver.onPacket(packet.view(), header, changes);
            ack.clear();
            receiver.writeAck(ack);
            ByteReader reader(ack.view());
            (void)sender.onAck(reader);
            now += 1000;
        }
    };
    std::int64_t start = cytest::nowUs();
    drain();
    const double fullMs = msSince(start);
    const std::size_t fullBytes = bytes;
    const std::size_t fullPackets = packets;

    // Everything moves a little: the steady state of a busy scene.
    bytes = 0;
    packets = 0;
    for (const NetEntityId id : ids) {
        world.mutate(id, [](EntityData &d) {
            d.state.position.x += 37.0;
            d.state.velocity.x = 200.0f;
            d.state.payload[3] ^= 0x55;
        });
    }
    start = cytest::nowUs();
    drain();
    const double deltaMs = msSince(start);
    std::printf("    2000 entities, full state: %zu bytes in %zu packets (%.1f B/entity), %.2f ms encode+decode+ack\n",
                fullBytes, fullPackets, static_cast<double>(fullBytes) / 2000.0, fullMs);
    std::printf("    2000 entities, delta:      %zu bytes in %zu packets (%.1f B/entity), %.2f ms encode+decode+ack\n",
                bytes, packets, static_cast<double>(bytes) / 2000.0, deltaMs);
    std::printf("    (position kept bit-exact at 10^9 cm = 10^7 m; a raw double3 alone is 24 bytes)\n");
}

/// Latency of an authority handoff across two SimNodes, without and with the durable step.
CY_TEST(handoff_latency) {
    for (const bool withDatabase : {false, true}) {
        cytest::Network network(cytest::Transport::Udp); // real sockets on 127.0.0.1
        cytest::Endpoint layerClients = network.make("layer-clients");
        cytest::Endpoint layerMesh = network.make("layer-mesh");
        auto layer = ReplicationLayer::create(layerClients.backend, layerMesh.backend).value();
        (void)layer->listenClients(layerClients.listenSpec());
        (void)layer->listenMesh(layerMesh.listenSpec());
        auto database = std::make_shared<InMemoryDb>();
        struct Node {
            cytest::Endpoint end;
            std::unique_ptr<SimNode> sim;
            std::shared_ptr<AsyncDbService> db;
            std::unique_ptr<EntityLeaseKeeper> keeper;
        };
        std::vector<std::unique_ptr<Node>> nodes;
        for (NodeId id = 1; id <= 2; ++id) {
            auto node = std::make_unique<Node>();
            node->end = network.make("node" + std::to_string(id));
            SimNodeConfig config;
            config.nodeId = id;
            config.maxHandoffsPerTick = 64;
            node->sim = SimNode::create(node->end.backend, config).value();
            node->db = std::make_shared<AsyncDbService>(database);
            node->keeper = std::make_unique<EntityLeaseKeeper>(node->db, id);
            if (withDatabase) {
                Node *raw = node.get();
                raw->sim->callbacks.preCommit = [raw](NetEntityId e, NodeId to, AuthorityHandoff::PreCommitDone done) {
                    raw->keeper->preCommit(e, to, raw->sim->world().find(e)->data, monotonicNowUs(), std::move(done));
                };
                raw->sim->callbacks.onEntityAcquired = [raw](NetEntityId e, NodeId, std::span<const std::uint8_t> extra) {
                    (void)raw->keeper->adopt(e, extra);
                };
            }
            (void)node->sim->connect(layerMesh.id, layerMesh.address());
            nodes.push_back(std::move(node));
        }
        // Tick as fast as possible: the measurement is the protocol, not a 60 Hz cadence.
        const auto step = [&](std::int64_t now) {
            layer->tick(now);
            for (auto &node : nodes) {
                node->db->pump(now);
                node->sim->tick(now);
            }
        };
        (void)cytest::pumpUntil(10'000, step, [&] { return layer->nodes().size() == 2; }, 2000);
        (void)layer->addZone({{0.0, 0.0, -50'000.0}, {100'000.0, 100'000.0, 50'000.0}}, 1); // two 1 km zones side by side
        (void)layer->addZone({{100'000.0, 0.0, -50'000.0}, {200'000.0, 100'000.0, 50'000.0}}, 2);
        (void)cytest::pumpUntil(5000, step, [&] { return !nodes[0]->sim->zones().empty(); }, 2000);

        constexpr int kEntities = 200;
        std::vector<NetEntityId> ids;
        int owned = 0;
        for (int i = 0; i < kEntities; ++i) {
            EntityData data;
            data.state.position = {50'000.0, 200.0 + i * 400.0, 0.0};
            data.state.payload = blob(48, 0x22);
            ids.push_back(nodes[0]->sim->spawn(data).id);
            if (withDatabase) {
                nodes[0]->keeper->own(ids.back(), monotonicNowUs(), [&](Status s) { owned += s.ok() ? 1 : 0; });
            }
        }
        (void)cytest::pumpUntil(10'000, step, [&] { return !withDatabase || owned == kEntities; }, 2000);
        // All of them step across the border at once.
        for (const NetEntityId id : ids) {
            nodes[0]->sim->world().mutate(id, [](EntityData &d) { d.state.position.x = 105'000.0; });
        }
        const std::int64_t start = cytest::nowUs();
        (void)cytest::pumpUntil(
            30'000, step, [&] { return nodes[0]->sim->handoff().stats().completed == kEntities; }, 2000);
        const HandoffStats &stats = nodes[0]->sim->handoff().stats();
        std::printf("    %s: %llu handoffs in %.0f ms; per handoff mean %.2f ms, worst %.2f ms "
                    "(Prepare to CommitAck, 2 kHz loop, loopback UDP)\n",
                    withDatabase ? "with database flush + lease transfer" : "without persistence             ",
                    static_cast<unsigned long long>(stats.completed), msSince(start),
                    stats.completed ? stats.totalLatencyMs / static_cast<double>(stats.completed) : 0.0,
                    stats.worstLatencyMs);
        for (auto &node : nodes) {
            node->sim.reset();
            node->keeper.reset();
            node->db.reset();
            node->end.shutdown();
        }
        layer.reset();
        layerClients.shutdown();
        layerMesh.shutdown();
    }
}

/// Raw throughput of the built-in backends, and of the asynchronous service on top of them.
CY_TEST(database_ops_per_second) {
    constexpr int kOps = 50'000;
    const auto value = blob(128, 0x33);
    const auto run = [&](const char *label, IDatabaseBackend &db) {
        std::int64_t start = cytest::nowUs();
        for (int i = 0; i < kOps; ++i) {
            (void)db.putCas("players", "p" + std::to_string(i % 5000), kAnyVersion, value);
        }
        const double putMs = msSince(start);
        start = cytest::nowUs();
        std::size_t found = 0;
        for (int i = 0; i < kOps; ++i) {
            found += db.get("players", "p" + std::to_string(i % 5000)).ok() ? 1 : 0;
        }
        const double getMs = msSince(start);
        start = cytest::nowUs();
        for (int i = 0; i < kOps / 10; ++i) {
            const DbOp trade[] = {DbOp::put("inv", "a" + std::to_string(i % 500), kAnyVersion, value),
                                  DbOp::put("inv", "b" + std::to_string(i % 500), kAnyVersion, value)};
            (void)db.batchTransaction(trade);
        }
        const double txMs = msSince(start);
        std::printf("    %-22s put %8.0f ops/s   get %9.0f ops/s   2-record transaction %8.0f tx/s%s\n", label,
                    kOps / putMs * 1000.0, kOps / getMs * 1000.0, kOps / 10 / txMs * 1000.0,
                    found == static_cast<std::size_t>(kOps) ? "" : "  (!)");
    };
    InMemoryDb memory;
    run("InMemoryDb", memory);

    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("cynodyr_measure_" + std::to_string(cytest::nowUs()));
    std::error_code ec;
    for (const auto sync : {WalOptions::Sync::None, WalOptions::Sync::Flush}) {
        std::filesystem::remove_all(dir, ec);
        WalOptions options;
        options.sync = sync;
        auto wal = WalFileDb::open(dir, options);
        if (wal.ok()) {
            run(sync == WalOptions::Sync::None ? "WalFileDb (Sync::None)" : "WalFileDb (Sync::Flush)", *wal.value());
            const std::int64_t start = cytest::nowUs();
            const std::uint64_t logBytes = wal.value()->walBytes();
            (void)wal.value()->compact();
            const double compactMs = msSince(start);
            wal.value().reset();
            const std::int64_t reopenStart = cytest::nowUs();
            auto reopened = WalFileDb::open(dir, options);
            std::printf("    %-22s compaction of a %.1f MiB log: %.1f ms; reopen from snapshot: %.1f ms (%zu records)\n", "",
                        static_cast<double>(logBytes) / (1024.0 * 1024.0), compactMs, msSince(reopenStart),
                        reopened.ok() ? reopened.value()->recordCount() : 0);
        }
    }
    std::filesystem::remove_all(dir, ec);

    // Through AsyncDbService: submission cost on the tick thread, and end-to-end throughput.
    auto backend = std::make_shared<InMemoryDb>();
    AsyncDbService db(backend);
    int done = 0;
    std::int64_t start = cytest::nowUs();
    for (int i = 0; i < kOps; ++i) {
        db.putCas("players", "p" + std::to_string(i % 5000), kAnyVersion, value,
                  [&](Result<std::uint64_t>) { ++done; });
    }
    const double submitMs = msSince(start);
    while (done < kOps) {
        db.pump(cytest::nowUs());
    }
    const double totalMs = msSince(start);
    std::printf("    AsyncDbService         submit %.2f us/op on the tick thread; %8.0f ops/s end to end\n",
                submitMs * 1000.0 / kOps, kOps / totalMs * 1000.0);

    start = cytest::nowUs();
    for (int tick = 0; tick < 600; ++tick) { // ten seconds of game at 60 Hz, compressed
        for (int e = 0; e < 1000; ++e) {
            db.writeBehind("entities", "e" + std::to_string(e), value);
        }
    }
    const double markMs = msSince(start);
    bool flushed = false;
    db.flush([&](Status) { flushed = true; });
    while (!flushed) {
        db.pump(cytest::nowUs());
    }
    const AsyncDbStats stats = db.stats();
    std::printf("    write-behind           600 000 dirty marks in %.0f ms (%.2f us each) -> %llu database writes\n", markMs,
                markMs * 1000.0 / 600'000.0, static_cast<unsigned long long>(stats.writeBehindWrites));
}

CY_TEST_MAIN()
