// Milestone 0 contracts: hashes, serialization, LWC types, rate limiting, channel map, bandwidth
// budget, clock synchronisation, and the SessionBridge on CyTransport::Loopback and CyTransport::Udp.

#include "TestHarness.h"
#include "TestNet.h"

#include <cynodyr/core/ClockSync.h>
#include <cynodyr/core/Hash.h>
#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/RateLimiter.h>
#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/core/Version.h>
#include <cynodyr/replication/NetEntity.h>
#include <cynodyr/transport/BandwidthBudget.h>
#include <cynodyr/transport/ChannelMap.h>
#include <cynodyr/transport/SessionBridge.h>

#include <cyskalyr/core/Approx.h>
#include <cyskalyr/core/Scalar.h>
#include <cyskalyr/core/Version.h>

#include <cysokl/types/Random.h>

#include <cstdint>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

using namespace cynodyr;
using cytest::Transport;

// ---------------------------------------------------------------------------------------------------
// Pure contracts
// ---------------------------------------------------------------------------------------------------

CY_TEST(CySkalyr_LinkedAsBuiltAndStrictFloatingPoint) {
    // Headers and library of one CySkalyr, built against the CySokl this process links (one copy).
    CHECK(cyskalyr::linkedVersion() == cyskalyr::kCySkalyrVersion);
    CHECK(cyskalyr::builtAgainstCySoklVersion() == cysokl::linkedVersion());
    // No contraction and no fast-math: in CySkalyr, in CyNodyr's sources and in this test.
    CHECK(cyskalyr::libraryFloatEnvironmentIsStrict());
    CHECK(libraryFloatEnvironmentIsStrict());
    CHECK(cyskalyr::floatEnvironmentIsStrict());
}

CY_TEST(Hash_Xxh64MatchesReferenceVectors) {
    CHECK(xxh64(std::string_view("")) == 0xEF46DB3751D8E999ULL);
    CHECK(xxh64(std::string_view("a")) == 0xD24EC4F1A98C6E5BULL);
    CHECK(xxh64(std::string_view("abc")) == 0x44BC2CF5AD770999ULL);
    // The byte and the text overloads agree, on every length class (tail, 4, 8 and 32 byte stripes).
    std::string text;
    for (int i = 0; i < 100; ++i) {
        text.push_back(static_cast<char>('A' + i % 26));
        const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
        CHECK(xxh64(bytes, 7) == xxh64(std::string_view(text), 7));
    }
    CHECK(xxh64(std::string_view("abc"), 1) != xxh64(std::string_view("abc"), 2));

    static constexpr RpcId kFire = rpcId("Weapon.Fire");
    static_assert(kFire != 0);
    CHECK(kFire == rpcId(std::string("Weapon.") + "Fire"));
    CHECK(rpcId("Weapon.Fire") != rpcId("Weapon.Reload"));
    CHECK(typeId("Player") != 0);
}

CY_TEST(Serializer_RoundTripAndBounds) {
    ByteWriter writer;
    writer.u8(0xAB);
    writer.u16(0xBEEF);
    writer.u32(0xDEADBEEFu);
    writer.u64(0x0123456789ABCDEFULL);
    writer.i64(-42);
    writer.f32(3.5f);
    writer.f64(1.0e7 + 0.000001);
    writer.varU(0);
    writer.varU(127);
    writer.varU(128);
    writer.varU(~0ULL);
    writer.varI(-1);
    writer.varI(INT64_MIN);
    writer.varI(INT64_MAX);
    writer.str("cynodyr");
    const std::uint8_t blob[] = {1, 2, 3, 4, 5};
    writer.bytes(blob);
    writer.vec3d({1.0e7, -2.5, 3.25});

    ByteReader reader(writer.view());
    CHECK(reader.u8() == 0xAB);
    CHECK(reader.u16() == 0xBEEF);
    CHECK(reader.u32() == 0xDEADBEEFu);
    CHECK(reader.u64() == 0x0123456789ABCDEFULL);
    CHECK(reader.i64() == -42);
    CHECK(reader.f32() == 3.5f);
    CHECK(reader.f64() == 1.0e7 + 0.000001);
    CHECK(reader.varU() == 0);
    CHECK(reader.varU() == 127);
    CHECK(reader.varU() == 128);
    CHECK(reader.varU() == ~0ULL);
    CHECK(reader.varI() == -1);
    CHECK(reader.varI() == INT64_MIN);
    CHECK(reader.varI() == INT64_MAX);
    CHECK(reader.str(64) == "cynodyr");
    const auto read = reader.bytes(16);
    CHECK(read.size() == 5 && read[4] == 5);
    CHECK((reader.vec3d() == cyskalyr::DVec3{1.0e7, -2.5, 3.25}));
    CHECK(reader.ok() && reader.atEnd());

    // Reading past the end fails without touching memory, and the failure is sticky.
    CHECK(reader.u32() == 0);
    CHECK(!reader.ok());
    CHECK(reader.u8() == 0);

    // A length prefix larger than the bound, or than the data, is rejected.
    ByteWriter longString;
    longString.str("0123456789");
    ByteReader bounded(longString.view());
    CHECK(bounded.str(4).empty());
    CHECK(!bounded.ok());
    const std::uint8_t lying[] = {0x7F, 1, 2};
    ByteReader truncated(lying);
    CHECK(truncated.bytes(1024).empty());
    CHECK(!truncated.ok());

    // A varint that never ends, and one that overflows 64 bits.
    const std::uint8_t endless[] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80};
    ByteReader r1(endless);
    (void)r1.varU();
    CHECK(!r1.ok());
    const std::uint8_t overflow[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F};
    ByteReader r2(overflow);
    (void)r2.varU();
    CHECK(!r2.ok());
}

// The entity state is laid out rotation (16 bytes, aligned on 16) first, then position (24) and
// velocity (12): no padding between them; 52 bytes, so the payload vector starts at 56 (its own
// 8-byte alignment) and the whole struct is rounded up to the quaternion's 16.
static_assert(alignof(EntityState) == 16);
static_assert(sizeof(EntityState) == (56 + sizeof(std::vector<std::uint8_t>) + 15) / 16 * 16);

CY_TEST(Serializer_XorDeltaRoundTripAndRejectsMalformed) {
    const INetSerializer &codec = defaultNetSerializer();
    cysokl::Pcg32 rng{1234};
    for (int round = 0; round < 300; ++round) {
        std::vector<std::uint8_t> baseline(rng.nextBounded(96));
        std::vector<std::uint8_t> current(rng.nextBounded(96));
        for (auto &b : baseline) {
            b = static_cast<std::uint8_t>(rng.nextU32());
        }
        for (std::size_t i = 0; i < current.size(); ++i) {
            // Mostly identical to the baseline, as real entity payloads are.
            const bool keep = i < baseline.size() && rng.nextBounded(4) != 0;
            current[i] = keep ? baseline[i] : static_cast<std::uint8_t>(rng.nextU32());
        }
        ByteWriter writer;
        codec.encodeDelta(1, baseline, current, writer);
        ByteReader reader(writer.view());
        std::vector<std::uint8_t> decoded;
        CHECK(codec.decodeDelta(1, baseline, reader, decoded, 1024));
        CHECK(reader.ok() && reader.atEnd());
        CHECK(decoded == current);
    }
    // An unchanged payload costs three bytes whatever its size.
    const std::vector<std::uint8_t> same(200, 0x5A);
    ByteWriter writer;
    codec.encodeDelta(1, same, same, writer);
    CHECK(writer.size() <= 5);

    std::vector<std::uint8_t> out;
    const std::uint8_t tooLarge[] = {0xFF, 0xFF, 0x03}; // claims 65535 bytes
    ByteReader r1(tooLarge);
    CHECK(!codec.decodeDelta(1, {}, r1, out, 1024));
    const std::uint8_t stuck[] = {0x04, 0x00, 0x00}; // a run of nothing: would never progress
    ByteReader r2(stuck);
    CHECK(!codec.decodeDelta(1, {}, r2, out, 1024));
    const std::uint8_t overrun[] = {0x04, 0x02, 0x05, 1, 2, 3, 4, 5}; // literal longer than the payload
    ByteReader r3(overrun);
    CHECK(!codec.decodeDelta(1, {}, r3, out, 1024));
}

CY_TEST(Types_EntityIdsAndLargeWorldCoordinates) {
    const NetEntityId id = NetEntityId::make(7, 123456);
    CHECK(id.valid());
    CHECK(id.allocator() == 7);
    CHECK(id.serial() == 123456);
    CHECK(!NetEntityId{}.valid());
    CHECK(NetEntityId::make(1, 5) != NetEntityId::make(2, 5));
    std::set<std::uint64_t> unique;
    for (NodeId node = 1; node <= 4; ++node) {
        for (std::uint64_t serial = 1; serial <= 1000; ++serial) {
            unique.insert(NetEntityId::make(node, serial).value);
        }
    }
    CHECK(unique.size() == 4000);

    // Centimetres (CySkalyr's unit): one millimetre is still resolved ten thousand kilometres away.
    const cyskalyr::DVec3 far{1.0e9, -1.0e9, 1.0e9};
    const cyskalyr::DVec3 moved = far + cyskalyr::DVec3{0.1, 0.1, 0.1};
    CHECK(moved != far);
    CHECK(cyskalyr::abs(cyskalyr::distance(moved, far) - cyskalyr::sqrt(3.0) * 0.1) < 1e-6);

    // Sectors of 2^16 cm (655.36 m), the lower faces included.
    const cyskalyr::SectorCoord sector = cyskalyr::sectorOf(moved);
    CHECK(sector.x == 15258 && sector.y == -15259 && sector.z == 15258);
    const cyskalyr::Vec3 local = cyskalyr::localInSector(moved, sector);
    CHECK(local.x >= 0.0f && local.x < static_cast<float>(cyskalyr::kDefaultSectorSize));
    CHECK(cyskalyr::distance(cyskalyr::worldFromSector(sector, local), moved) < 0.1);
    CHECK(cyskalyr::sectorOf(cyskalyr::DVec3{-0.5, 0.0, 0.0}).x == -1);

    // Zones of 1000 m that share a face.
    const cyskalyr::DAabb zoneA{{0, 0, 0}, {100'000, 100'000, 100'000}};
    const cyskalyr::DAabb zoneB{{100'000, 0, 0}, {200'000, 100'000, 100'000}};
    const cyskalyr::DVec3 border{100'000, 50'000, 50'000};
    // A point of the shared face belongs to one zone only.
    CHECK(!cyskalyr::containsHalfOpen(zoneA, border) && cyskalyr::containsHalfOpen(zoneB, border));
    CHECK(cyskalyr::sqrt(cyskalyr::distanceSquared(zoneA, cyskalyr::DVec3{120'000, 50'000, 50'000})) == 20'000.0);
    CHECK(cyskalyr::distanceSquared(zoneA, cyskalyr::DVec3{50'000, 50'000, 50'000}) == 0.0);
    CHECK(cyskalyr::depthInside(zoneA, cyskalyr::DVec3{90'000, 50'000, 50'000}) == 10'000.0);
    CHECK(!cyskalyr::overlapsInterior(zoneA, zoneB));
    CHECK(cyskalyr::overlapsInterior(cyskalyr::inflated(zoneA, 100.0), zoneB));
}

CY_TEST(RateLimiter_BurstThenSustainedRate) {
    RateLimiter limiter({10.0, 20.0});
    const PeerId flooder = cytransport::loopback::makeLoopbackPeerId("flooder");
    const PeerId polite = cytransport::loopback::makeLoopbackPeerId("polite");
    TimeUs now = 1'000'000;
    int allowed = 0;
    for (int i = 0; i < 1000; ++i) {
        allowed += limiter.allow(flooder, now) ? 1 : 0;
    }
    CHECK(allowed == 20); // the burst, nothing more
    CHECK(limiter.violations(flooder) == 980);
    CHECK(limiter.allow(polite, now)); // one peer's flood does not starve another
    now += 1'000'000;
    allowed = 0;
    for (int i = 0; i < 1000; ++i) {
        allowed += limiter.allow(flooder, now) ? 1 : 0;
    }
    CHECK(allowed == 10); // one second of refill
    limiter.forget(flooder);
    CHECK(limiter.violations(flooder) == 0);
    CHECK(limiter.violations(polite) == 0);
}

CY_TEST(ChannelMap_ProtocolIdsAreValidAndDistinct) {
    std::set<std::string> ids;
    for (std::size_t i = 0; i < kStreamKindCount; ++i) {
        const auto id = protocolIdOf(static_cast<StreamKind>(i));
        CHECK(cytransport::isValidProtocolId(id));
        ids.insert(std::string(id));
    }
    CHECK(ids.size() == kStreamKindCount);
    CHECK(protocolIdOf(StreamKind::Control) == "cynodyr/control/1.0");
    CHECK(priorityOf(StreamKind::Control) == cytransport::StreamPriority::Realtime);
    CHECK(priorityOf(StreamKind::Rpc) == cytransport::StreamPriority::High);
    CHECK(priorityOf(StreamKind::Mesh) == cytransport::StreamPriority::Realtime);
    CHECK(priorityOf(StreamKind::Bulk) == cytransport::StreamPriority::Background);
    static_assert(static_cast<int>(DatagramChannel::Input) == 0 && static_cast<int>(DatagramChannel::Snapshot) == 1 &&
                  static_cast<int>(DatagramChannel::Unreliable) == 2);
}

CY_TEST(BandwidthBudget_FollowsLinkMetrics) {
    BandwidthConfig config;
    config.maxBps = 400'000;
    config.minBps = 40'000;
    config.linkShare = 0.5;
    config.burstSeconds = 0.1;
    config.minBurstBytes = 0;
    BandwidthBudget budget(config);
    cytransport::LinkMetrics metrics;

    TimeUs now = 0;
    budget.update(metrics, now); // unknown bandwidth: the game ceiling applies
    CHECK(budget.currentBps() == 400'000);
    CHECK(budget.available() == 5000); // 0.1 s of 50 kB/s

    // Spending faster than the rate is impossible over time.
    std::uint64_t sent = 0;
    for (int tick = 0; tick < 600; ++tick) {
        now += 16'667;
        budget.update(metrics, now);
        while (budget.available() >= 500) {
            budget.consume(500);
            sent += 500;
        }
    }
    const double seconds = 600 * 16'667 / 1e6;
    CHECK(static_cast<double>(sent) <= 50'000.0 * seconds + 5000.0 + 500.0);
    CHECK(static_cast<double>(sent) >= 50'000.0 * seconds * 0.95);

    metrics.estimatedBandwidthBps = 200'000; // the link is the bottleneck: use the configured share
    budget.update(metrics, now);
    CHECK(budget.currentBps() == 100'000);
    metrics.estimatedBandwidthBps = 1'000; // never below the floor
    budget.update(metrics, now);
    CHECK(budget.currentBps() == 40'000);
    metrics.estimatedBandwidthBps = 0;
    metrics.packetLossRatio = 0.08; // random loss is not congestion
    budget.update(metrics, now);
    CHECK(budget.currentBps() == 400'000);
    metrics.packetLossRatio = 0.60; // heavy loss is
    budget.update(metrics, now);
    CHECK(budget.currentBps() < 400'000 && budget.currentBps() >= 200'000);
}

CY_TEST(ClockSync_ConvergesOnSyntheticJitter) {
    ClockSync clock;
    cysokl::Pcg32 rng{99};
    const auto jitter = [&rng] { return static_cast<TimeUs>(rng.nextBounded64(40'001)); }; // [0, 40 ms]
    const TimeUs trueOffset = 123'456'789;
    for (int i = 0; i < 60; ++i) {
        const TimeUs up = 40'000 + jitter();
        const TimeUs down = 40'000 + jitter();
        // offset measured = true + (up - down) / 2: the asymmetry of this exchange.
        clock.addSample(up + down, trueOffset + (up - down) / 2);
    }
    CHECK(clock.converged());
    CHECK(std::llabs(clock.offsetUs() - trueOffset) < 8'000);
    CHECK(clock.minRttMs() >= 80.0 && clock.minRttMs() < 110.0);
    CHECK(clock.rttMs() > 90.0 && clock.rttMs() < 150.0);
    CHECK(clock.jitterMs() > 0.0);
}

// ---------------------------------------------------------------------------------------------------
// SessionBridge on Loopback and Udp
// ---------------------------------------------------------------------------------------------------

namespace {

struct BridgePair {
    cytest::Endpoint serverEnd;
    cytest::Endpoint clientEnd;
    std::shared_ptr<SessionBridge> server;
    std::shared_ptr<SessionBridge> client;
    std::vector<BridgeEvent> serverEvents;
    std::vector<BridgeEvent> clientEvents;

    void poll() {
        server->poll([this](BridgeEvent &event) { serverEvents.push_back(std::move(event)); });
        client->poll([this](BridgeEvent &event) { clientEvents.push_back(std::move(event)); });
    }
    [[nodiscard]] static bool has(const std::vector<BridgeEvent> &events, BridgeEvent::Type type) {
        for (const auto &event : events) {
            if (event.type == type) {
                return true;
            }
        }
        return false;
    }
    ~BridgePair() {
        server.reset();
        client.reset();
        serverEnd.shutdown();
        clientEnd.shutdown();
    }
};

bool connectPair(cytest::Network &network, BridgePair &pair, const cytransport::NetworkSimConfig &sim,
                 const SessionBridgeOptions &serverOptions = {}, const SessionBridgeOptions &clientOptions = {}) {
    pair.serverEnd = network.make("server", sim);
    pair.clientEnd = network.make("client", sim);
    if (!pair.serverEnd.backend || !pair.clientEnd.backend) {
        return false;
    }
    auto server = SessionBridge::create(pair.serverEnd.backend, serverOptions);
    auto client = SessionBridge::create(pair.clientEnd.backend, clientOptions);
    if (!server || !client) {
        return false;
    }
    pair.server = server.value();
    pair.client = client.value();
    if (!pair.server->listen(pair.serverEnd.listenSpec())) {
        return false;
    }
    return pair.client->connect(pair.serverEnd.id, pair.serverEnd.address()).ok();
}

} // namespace

CY_NET_TEST(Bridge_ConnectDatagramsAndFramedStreams) {
    cytest::Network network(transport);
    BridgePair pair;
    REQUIRE(connectPair(network, pair, cytest::makeSim(20.0, 5.0, 0.02)));
    // One bridge per backend: the protocol handlers are already taken.
    CHECK(SessionBridge::create(pair.serverEnd.backend).code() == ErrorCode::AlreadyExists);

    REQUIRE(cytest::pumpUntil(
        8000, [&](std::int64_t) { pair.poll(); },
        [&] { return pair.client->isConnected(pair.serverEnd.id) && pair.server->isConnected(pair.clientEnd.id); }));
    CHECK(BridgePair::has(pair.clientEvents, BridgeEvent::Type::Connected));
    CHECK(BridgePair::has(pair.serverEvents, BridgeEvent::Type::Connected));
    CHECK(pair.client->maxDatagramSize(pair.serverEnd.id) >= 1000);
    CHECK(pair.client->peers().size() == 1);

    // Reliable framed messages: every stream kind, sizes from empty to larger than the transport's
    // stream window (which exercises the BufferFull backlog), order preserved per stream.
    cysokl::Pcg32 rng{7};
    std::vector<std::vector<std::uint8_t>> sent[kStreamKindCount];
    const std::size_t sizes[] = {0, 1, 3, 100, 1500, 70'000, 150'000, 17};
    for (std::size_t kind = 0; kind < kStreamKindCount; ++kind) {
        for (int i = 0; i < 16; ++i) {
            std::vector<std::uint8_t> message(sizes[static_cast<std::size_t>(i) % std::size(sizes)]);
            for (auto &b : message) {
                b = static_cast<std::uint8_t>(rng.nextU32());
            }
            CHECK(pair.client->sendMessage(pair.serverEnd.id, static_cast<StreamKind>(kind), message).ok());
            sent[kind].push_back(std::move(message));
        }
    }
    std::vector<std::uint8_t> huge((1u << 20) + 1);
    CHECK(pair.client->sendMessage(pair.serverEnd.id, StreamKind::Bulk, huge).code() == ErrorCode::TooLarge);

    // Datagrams: both directions, every channel but the bridge's own.
    int datagramsToServer = 0;
    int datagramsToClient = 0;
    std::size_t received[kStreamKindCount] = {};
    bool orderOk = true;
    int sentRounds = 0;
    const bool done = cytest::pumpUntil(
        20'000,
        [&](std::int64_t) {
            if (sentRounds < 120) {
                ++sentRounds;
                for (std::uint8_t channel = 0; channel < 7; ++channel) {
                    const std::uint8_t payload[] = {channel, 0xC1, 0xC2};
                    (void)pair.client->sendDatagram(pair.serverEnd.id, static_cast<DatagramChannel>(channel), payload);
                    (void)pair.server->sendDatagram(pair.clientEnd.id, static_cast<DatagramChannel>(channel), payload);
                }
            }
            pair.serverEvents.clear();
            pair.clientEvents.clear();
            pair.poll();
            for (const auto &event : pair.serverEvents) {
                if (event.type == BridgeEvent::Type::Datagram) {
                    CHECK(event.payload.size() == 3 && event.payload[0] == static_cast<std::uint8_t>(event.channel));
                    ++datagramsToServer;
                } else if (event.type == BridgeEvent::Type::Message) {
                    const auto kind = static_cast<std::size_t>(event.stream);
                    if (received[kind] >= sent[kind].size() || sent[kind][received[kind]] != event.payload) {
                        orderOk = false;
                    }
                    ++received[kind];
                }
            }
            for (const auto &event : pair.clientEvents) {
                datagramsToClient += event.type == BridgeEvent::Type::Datagram ? 1 : 0;
            }
        },
        [&] {
            for (std::size_t kind = 0; kind < kStreamKindCount; ++kind) {
                if (received[kind] != sent[kind].size()) {
                    return false;
                }
            }
            return sentRounds >= 120;
        });
    CHECK(done);
    CHECK(orderOk);
    // 2 % simulated loss: nearly all of the 840 datagrams arrive, in each direction.
    CHECK_MSG(datagramsToServer > 700 && datagramsToServer <= 840 * 2, std::to_string(datagramsToServer));
    CHECK_MSG(datagramsToClient > 700 && datagramsToClient <= 840 * 2, std::to_string(datagramsToClient));
    const std::uint8_t big[4000] = {};
    CHECK(pair.client->sendDatagram(pair.serverEnd.id, DatagramChannel::Snapshot, big).code() == ErrorCode::TooLarge);

    const BridgeStats stats = pair.client->stats();
    CHECK(stats.messagesSent == 4 * 16);
    CHECK(stats.protocolViolations == 0 && stats.timeouts == 0);

    // A remote close is reported once; a local disconnect is silent.
    pair.serverEvents.clear();
    pair.clientEvents.clear();
    pair.client->disconnect(pair.serverEnd.id);
    CHECK(!pair.client->isConnected(pair.serverEnd.id));
    CHECK(cytest::pumpUntil(
        5000, [&](std::int64_t) { pair.poll(); },
        [&] { return BridgePair::has(pair.serverEvents, BridgeEvent::Type::Disconnected); }));
    CHECK(!BridgePair::has(pair.clientEvents, BridgeEvent::Type::Disconnected));
    CHECK(pair.client->sendMessage(pair.serverEnd.id, StreamKind::Rpc, {}).code() == ErrorCode::Disconnected);
    CHECK(pair.client->sendDatagram(pair.serverEnd.id, DatagramChannel::Input, {}).code() == ErrorCode::Disconnected);
}

CY_NET_TEST(Bridge_RejectsForeignApplication) {
    cytest::Network network(transport);
    BridgePair pair;
    SessionBridgeOptions serverOptions;
    serverOptions.appId = 0x11111111;
    SessionBridgeOptions clientOptions;
    clientOptions.appId = 0x22222222;
    REQUIRE(connectPair(network, pair, {}, serverOptions, clientOptions));
    CHECK(cytest::pumpUntil(
        8000, [&](std::int64_t) { pair.poll(); },
        [&] { return BridgePair::has(pair.clientEvents, BridgeEvent::Type::ConnectFailed); }));
    CHECK(!BridgePair::has(pair.clientEvents, BridgeEvent::Type::Connected));
    CHECK(!BridgePair::has(pair.serverEvents, BridgeEvent::Type::Connected));
    CHECK(!pair.client->isConnected(pair.serverEnd.id));
    CHECK(pair.client->stats().protocolViolations + pair.server->stats().protocolViolations >= 1);

    // Connecting to nobody fails cleanly too.
    const PeerId nobody = network.make("nobody").id;
    pair.clientEvents.clear();
    if (pair.client->connect(nobody, transport == Transport::Udp ? "127.0.0.1:9" : "", std::chrono::milliseconds(700))
            .ok()) {
        CHECK(cytest::pumpUntil(
            6000, [&](std::int64_t) { pair.poll(); },
            [&] { return BridgePair::has(pair.clientEvents, BridgeEvent::Type::ConnectFailed); }));
    }
}

CY_NET_TEST(Bridge_KeepaliveDetectsSilentPeer) {
    cytest::Network network(transport);
    BridgePair pair;
    SessionBridgeOptions options;
    options.keepAliveIntervalUs = 50'000;
    options.peerTimeoutUs = 400'000;
    REQUIRE(connectPair(network, pair, cytest::makeSim(30.0, 5.0, 0.05), options, options));
    REQUIRE(cytest::pumpUntil(
        8000, [&](std::int64_t) { pair.poll(); },
        [&] { return pair.client->isConnected(pair.serverEnd.id) && pair.server->isConnected(pair.clientEnd.id); }));

    // Idle but alive for well over the timeout: keepalives hold the session, despite 5 % loss.
    pair.serverEvents.clear();
    pair.clientEvents.clear();
    cytest::pumpFor(1500, [&](std::int64_t) { pair.poll(); });
    CHECK(!BridgePair::has(pair.serverEvents, BridgeEvent::Type::Disconnected));
    CHECK(!BridgePair::has(pair.clientEvents, BridgeEvent::Type::Disconnected));

    // The server process freezes (it stops polling): the transport session stays up, yet the client
    // notices within the timeout.
    const std::int64_t frozenAt = cytest::nowUs();
    CHECK(cytest::pumpUntil(
        5000, [&](std::int64_t) { pair.client->poll([&](BridgeEvent &e) { pair.clientEvents.push_back(std::move(e)); }); },
        [&] { return BridgePair::has(pair.clientEvents, BridgeEvent::Type::Disconnected); }));
    const double detectMs = static_cast<double>(cytest::nowUs() - frozenAt) / 1000.0;
    CHECK_MSG(detectMs < 1000.0, std::to_string(detectMs));
    for (const auto &event : pair.clientEvents) {
        if (event.type == BridgeEvent::Type::Disconnected) {
            CHECK(event.reason == ErrorCode::Timeout);
        }
    }
    CHECK(pair.client->stats().timeouts == 1);
    std::printf("    silent peer detected after %.0f ms\n", detectMs);
}

CY_NET_TEST(ClockSync_ConvergesOverTransport_120msPingWithJitter) {
    cytest::Network network(transport);
    BridgePair pair;
    REQUIRE(connectPair(network, pair, cytest::makeSim(60.0, 20.0, 0.08)));
    REQUIRE(cytest::pumpUntil(
        10'000, [&](std::int64_t) { pair.poll(); },
        [&] { return pair.client->isConnected(pair.serverEnd.id) && pair.server->isConnected(pair.clientEnd.id); }));

    // The server clock is the local monotonic clock plus an offset the client has to discover.
    const TimeUs trueOffset = 9'876'543'210;
    ClockSyncConfig clockConfig;
    clockConfig.minSamples = 32; // keep the fast ping cadence until the window is well filled
    ClockSync clock(clockConfig);
    const auto step = [&](std::int64_t now) {
        if (clock.wantsPing(now)) {
            ByteWriter ping;
            ping.u8(static_cast<std::uint8_t>(UnreliableMsg::Ping));
            clock.writePing(now, ping);
            (void)pair.client->sendDatagram(pair.serverEnd.id, DatagramChannel::Unreliable, ping.view());
        }
        pair.server->poll([&](BridgeEvent &event) {
            if (event.type != BridgeEvent::Type::Datagram || event.channel != DatagramChannel::Unreliable) {
                return;
            }
            ByteReader reader(event.payload);
            if (reader.u8() != static_cast<std::uint8_t>(UnreliableMsg::Ping)) {
                return;
            }
            ByteWriter pong;
            pong.u8(static_cast<std::uint8_t>(UnreliableMsg::Pong));
            if (ClockSync::writePong(reader, monotonicNowUs() + trueOffset, pong)) {
                (void)pair.server->sendDatagram(event.peer, DatagramChannel::Unreliable, pong.view());
            }
        });
        pair.client->poll([&](BridgeEvent &event) {
            if (event.type != BridgeEvent::Type::Datagram || event.channel != DatagramChannel::Unreliable) {
                return;
            }
            ByteReader reader(event.payload);
            if (reader.u8() == static_cast<std::uint8_t>(UnreliableMsg::Pong)) {
                (void)clock.onPong(reader, monotonicNowUs());
            }
        });
    };
    REQUIRE(cytest::pumpUntil(10'000, step, [&] { return clock.converged(); }, 120));
    const double errorMs = static_cast<double>(clock.offsetUs() - trueOffset) / 1000.0;
    std::printf("    offset error %+.2f ms, rtt %.1f ms (min %.1f), jitter %.1f ms, %zu samples\n", errorMs,
                clock.rttMs(), clock.minRttMs(), clock.jitterMs(), clock.sampleCount());
    CHECK(clock.converged());
    CHECK_MSG(cyskalyr::abs(errorMs) < 15.0, std::to_string(errorMs));
    CHECK(clock.rttMs() > 80.0 && clock.rttMs() < 220.0);
    CHECK(clock.minRttMs() >= 75.0);
    const TimeUs local = monotonicNowUs();
    CHECK(std::llabs(clock.serverTimeUs(local) - (local + trueOffset)) < 15'000);
}

CY_TEST_MAIN()
