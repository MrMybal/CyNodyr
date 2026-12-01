// Milestone 5: the asynchronous server database layer.
//
//   - the IDatabaseBackend contract, on InMemoryDb and on WalFileDb;
//   - optimistic concurrency: an item cannot be duplicated by two servers racing on it;
//   - atomic transactions: a trade happens entirely or not at all, database failures included;
//   - AsyncDbService: a slow database never blocks a tick; write-behind coalesces dirty records;
//   - DistributedLease: the writes of a node that lost its lease are rejected (no split-brain);
//   - WalFileDb: exact recovery after a crash, torn and corrupt log tails, compaction;
//   - the lease follows an entity through an authority handoff of the server mesh, on
//     CyTransport::Loopback and CyTransport::Udp.

#include "TestHarness.h"
#include "TestNet.h"

#include <cynodyr/database/AsyncDbService.h>
#include <cynodyr/database/DistributedLease.h>
#include <cynodyr/database/InMemoryDb.h>
#include <cynodyr/database/WalFileDb.h>
#include <cynodyr/meshing/ReplicationLayer.h>
#include <cynodyr/meshing/SimNode.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <thread>

using namespace cynodyr;
using cytest::Transport;

namespace {

std::vector<std::uint8_t> bytes(std::string_view text) { return {text.begin(), text.end()}; }
std::string text(const std::vector<std::uint8_t> &value) { return {value.begin(), value.end()}; }

/// A fresh directory under the system's temporary directory, removed when the test ends.
struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string &name) {
        path = std::filesystem::temp_directory_path() /
               ("cynodyr_" + name + "_" + std::to_string(cytest::nowUs()));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

/// Pumps `db` until `done()` holds. @return false on timeout.
template <class Done>
bool await(AsyncDbService &db, Done &&done, int timeoutMs = 10'000) {
    const std::int64_t deadline = cytest::nowUs() + static_cast<std::int64_t>(timeoutMs) * 1000;
    for (;;) {
        db.pump(cytest::nowUs());
        if (done()) {
            return true;
        }
        if (cytest::nowUs() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void backendContract(IDatabaseBackend &db) {
    CHECK(db.get("items", "sword").code() == ErrorCode::NotFound);

    // Create only, then compare-and-set.
    const auto v1 = db.putCas("items", "sword", kNoVersion, bytes("wooden"));
    REQUIRE(v1.ok());
    CHECK(v1.value() != 0);
    CHECK(db.putCas("items", "sword", kNoVersion, bytes("dupe")).code() == ErrorCode::VersionConflict);
    const auto v2 = db.putCas("items", "sword", v1.value(), bytes("iron"));
    REQUIRE(v2.ok());
    CHECK(v2.value() > v1.value());
    CHECK(db.putCas("items", "sword", v1.value(), bytes("stale")).code() == ErrorCode::VersionConflict);
    CHECK(text(db.get("items", "sword").value().value) == "iron");
    CHECK(db.get("items", "sword").value().version == v2.value());
    const auto v3 = db.putCas("items", "sword", kAnyVersion, bytes("steel"));
    REQUIRE(v3.ok());
    CHECK(v3.value() > v2.value());

    // Delete, and versions are never reused afterwards.
    CHECK(db.del("items", "sword", v2.value()).code() == ErrorCode::VersionConflict);
    CHECK(db.del("items", "sword").ok());
    CHECK(db.get("items", "sword").code() == ErrorCode::NotFound);
    CHECK(db.del("items", "sword").code() == ErrorCode::NotFound);
    const auto v5 = db.putCas("items", "sword", kNoVersion, bytes("reforged"));
    REQUIRE(v5.ok());
    CHECK(v5.value() > v3.value());

    // A transaction applies entirely...
    const std::vector<DbOp> create{DbOp::put("inv", "alice", kNoVersion, bytes("a0")),
                                   DbOp::put("inv", "bob", kNoVersion, bytes("b0")),
                                   DbOp::check("inv", "carol", kNoVersion)};
    CHECK(db.batchTransaction(create).ok());
    const DbRecord alice = db.get("inv", "alice").value();
    const DbRecord bob = db.get("inv", "bob").value();
    CHECK(text(alice.value) == "a0" && text(bob.value) == "b0");
    // ...or not at all: the second operation's precondition fails, the first one is not applied.
    std::size_t failed = 99;
    const std::vector<DbOp> broken{DbOp::put("inv", "alice", alice.version, bytes("a1")),
                                   DbOp::put("inv", "bob", bob.version + 1000, bytes("b1")),
                                   DbOp::del("items", "sword")};
    CHECK(db.batchTransaction(broken, &failed).code() == ErrorCode::VersionConflict);
    CHECK(failed == 1);
    CHECK(db.get("inv", "alice").value() == alice);
    CHECK(db.get("inv", "bob").value() == bob);
    CHECK(db.get("items", "sword").ok());
    const std::vector<DbOp> twice{DbOp::put("inv", "alice", kAnyVersion, bytes("x")),
                                  DbOp::put("inv", "alice", kAnyVersion, bytes("y"))};
    CHECK(db.batchTransaction(twice).code() == ErrorCode::InvalidArgument);
    CHECK(db.get("inv", "alice").value() == alice);

    // Prefix queries, in key order.
    CHECK(db.putCas("inv", "carol", kNoVersion, bytes("c0")).ok());
    CHECK(db.putCas("inventory-log", "alice", kNoVersion, bytes("log")).ok());
    CHECK(db.putCas("inv", "zz/other", kNoVersion, bytes("z")).ok());
    const auto all = db.query("inv", "", 100);
    REQUIRE(all.ok());
    REQUIRE(all.value().size() == 4);
    CHECK(all.value()[0].key == "alice" && all.value()[1].key == "bob" && all.value()[2].key == "carol");
    const auto limited = db.query("inv", "", 2);
    CHECK(limited.ok() && limited.value().size() == 2);
    const auto prefixed = db.query("inv", "zz/", 100);
    CHECK(prefixed.ok() && prefixed.value().size() == 1 && text(prefixed.value()[0].record.value) == "z");
    CHECK(db.query("nothing", "", 10).value().empty());
    CHECK(db.flush().ok());
}

} // namespace

CY_TEST(Backend_ContractOnInMemoryDb) {
    InMemoryDb db;
    backendContract(db);
    CHECK(db.name() == "memory");
}

CY_TEST(Backend_ContractOnWalFileDb) {
    TempDir dir("contract");
    auto db = WalFileDb::open(dir.path);
    REQUIRE(db.ok());
    backendContract(*db.value());
    CHECK(db.value()->name() == "wal-file");
}

// ---------------------------------------------------------------------------------------------------
// Anti-duplication and atomicity
// ---------------------------------------------------------------------------------------------------

CY_TEST(Cas_TwoServersCannotDuplicateAnItem) {
    InMemoryDb db;
    CHECK(db.putCas("inv", "alice", kNoVersion, bytes("sword")).ok());
    CHECK(db.putCas("inv", "bob", kNoVersion, bytes("")).ok());
    CHECK(db.putCas("inv", "carol", kNoVersion, bytes("")).ok());

    // Two servers read Alice's inventory at the same moment (a duplication exploit: the player
    // triggers a trade with Bob on one and with Carol on the other).
    const DbRecord aliceSeenBy1 = db.get("inv", "alice").value();
    const DbRecord aliceSeenBy2 = db.get("inv", "alice").value();
    const DbRecord bob = db.get("inv", "bob").value();
    const DbRecord carol = db.get("inv", "carol").value();

    const std::vector<DbOp> toBob{DbOp::put("inv", "alice", aliceSeenBy1.version, bytes("")),
                                  DbOp::put("inv", "bob", bob.version, bytes("sword"))};
    const std::vector<DbOp> toCarol{DbOp::put("inv", "alice", aliceSeenBy2.version, bytes("")),
                                    DbOp::put("inv", "carol", carol.version, bytes("sword"))};
    CHECK(db.batchTransaction(toBob).ok());
    std::size_t failed = 99;
    CHECK(db.batchTransaction(toCarol, &failed).code() == ErrorCode::VersionConflict); // the loser must re-read
    CHECK(failed == 0);

    int swords = 0;
    const auto inventories = db.query("inv", "", 10); // kept alive for the loop
    REQUIRE(inventories.ok());
    for (const DbEntry &entry : inventories.value()) {
        swords += text(entry.record.value) == "sword" ? 1 : 0;
    }
    CHECK(swords == 1);
    CHECK(text(db.get("inv", "bob").value().value) == "sword");
    CHECK(text(db.get("inv", "carol").value().value).empty());

    // The same guarantee under real concurrency: read-modify-write loops never lose an update.
    CHECK(db.putCas("bank", "gold", kNoVersion, bytes("0")).ok());
    std::atomic<int> conflicts{0};
    std::vector<std::thread> servers;
    for (int s = 0; s < 8; ++s) {
        servers.emplace_back([&] {
            for (int i = 0; i < 200; ++i) {
                for (;;) {
                    const DbRecord gold = db.get("bank", "gold").value();
                    const int amount = std::stoi(text(gold.value)) + 1;
                    if (db.putCas("bank", "gold", gold.version, bytes(std::to_string(amount))).ok()) {
                        break;
                    }
                    ++conflicts;
                }
            }
        });
    }
    for (auto &server : servers) {
        server.join();
    }
    CHECK(text(db.get("bank", "gold").value().value) == "1600");
    std::printf("    8 servers x 200 deposits: 1600 gold, %d conflicts retried, none lost\n", conflicts.load());
}

CY_TEST(Transaction_IsAllOrNothingEvenWhenTheDatabaseFails) {
    InMemoryDb db;
    CHECK(db.putCas("inv", "alice", kNoVersion, bytes("sword")).ok());
    CHECK(db.putCas("inv", "bob", kNoVersion, bytes("gold")).ok());
    const DbRecord alice = db.get("inv", "alice").value();
    const DbRecord bob = db.get("inv", "bob").value();
    const std::vector<DbOp> trade{DbOp::put("inv", "alice", alice.version, bytes("gold")),
                                  DbOp::put("inv", "bob", bob.version, bytes("sword"))};

    db.failNext(1); // the database drops the connection in the middle of the trade
    CHECK(db.batchTransaction(trade).code() == ErrorCode::Unavailable);
    CHECK(db.get("inv", "alice").value() == alice); // nothing moved: no item created, none destroyed
    CHECK(db.get("inv", "bob").value() == bob);

    CHECK(db.batchTransaction(trade).ok()); // the retry goes through, once
    CHECK(text(db.get("inv", "alice").value().value) == "gold");
    CHECK(text(db.get("inv", "bob").value().value) == "sword");
    CHECK(db.batchTransaction(trade).code() == ErrorCode::VersionConflict); // and cannot be replayed
}

// ---------------------------------------------------------------------------------------------------
// AsyncDbService
// ---------------------------------------------------------------------------------------------------

CY_TEST(Async_ASlowDatabaseNeverBlocksTheTick) {
    auto backend = std::make_shared<InMemoryDb>();
    backend->setLatency(std::chrono::milliseconds(3)); // every operation is a 3 ms round trip
    AsyncDbService db(backend);

    int putsDone = 0;
    int getsDone = 0;
    int ticks = 0;
    double worstTickMs = 0.0;
    std::string lastRead;
    cytest::pumpUntil(
        30'000,
        [&](std::int64_t now) {
            const std::int64_t started = cytest::nowUs();
            if (ticks == 0) {
                // One tick asks for 250 operations: three quarters of a second of database time.
                for (int i = 0; i < 200; ++i) {
                    db.putCas("players", "p" + std::to_string(i % 10), kAnyVersion, bytes("v" + std::to_string(i)),
                              [&](Result<std::uint64_t> r) { putsDone += r.ok() ? 1 : 0; });
                }
                for (int i = 0; i < 50; ++i) {
                    db.get("players", "p9", [&](Result<DbRecord> r) {
                        ++getsDone;
                        if (r.ok()) {
                            lastRead = text(r.value().value);
                        }
                    });
                }
            }
            db.pump(now);
            worstTickMs = std::max(worstTickMs, static_cast<double>(cytest::nowUs() - started) / 1000.0);
            ++ticks;
        },
        [&] { return putsDone == 200 && getsDone == 50; });
    const AsyncDbStats stats = db.stats();
    std::printf("    250 operations at 3 ms each: %d ticks ran meanwhile, the database took at most %.2f ms of a tick "
                "(slowest backend call %.1f ms)\n",
                ticks, worstTickMs, stats.worstBackendMs);
    CHECK(putsDone == 200 && getsDone == 50);
    CHECK(ticks >= 30);           // the game kept ticking while the database worked
    CHECK(worstTickMs < 5.0);     // and no tick ever waited for it
    CHECK(stats.worstBackendMs >= 2.5);
    CHECK(lastRead == "v199");    // same priority: executed in submission order
    CHECK(text(backend->get("players", "p9").value().value) == "v199");
    CHECK(stats.submitted == 250 && stats.completed == 250 && stats.failed == 0);

    // Priorities: what a player waits for overtakes background work.
    // The worker is kept busy by a slow first request while the three others are queued behind it.
    std::vector<std::string> order;
    backend->setLatency(std::chrono::milliseconds(300));
    db.get("players", "p0", [&](Result<DbRecord>) { order.push_back("warmup"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // the worker is now inside that request
    backend->setLatency(std::chrono::milliseconds(3));
    db.query("players", "", 100, [&](Result<std::vector<DbEntry>> r) {
        order.push_back("low");
        CHECK(r.ok() && r.value().size() == 10);
    });
    db.get("players", "p1", [&](Result<DbRecord>) { order.push_back("normal"); });
    db.batchTransaction({DbOp::check("players", "p0", kAnyVersion)}, [&](Status s, std::size_t) {
        order.push_back("high");
        CHECK(s.ok());
    });
    CHECK(await(db, [&] { return order.size() == 4; }));
    REQUIRE(order.size() == 4);
    CHECK(order[1] == "high" && order[2] == "normal" && order[3] == "low");

    // A bounded queue: past the limit a request is refused at once instead of piling up.
    AsyncDbOptions small;
    small.maxQueued = 5;
    AsyncDbService bounded(backend, small);
    int accepted = 0;
    int refused = 0;
    for (int i = 0; i < 50; ++i) {
        bounded.putCas("queue", "k", kAnyVersion, bytes("x"), [&](Result<std::uint64_t> r) {
            (r.ok() ? accepted : refused) += 1;
            if (!r.ok()) {
                CHECK(r.code() == ErrorCode::BufferFull);
            }
        });
    }
    CHECK(await(bounded, [&] { return accepted + refused == 50; }));
    CHECK(refused >= 40 && accepted >= 5);
    CHECK(bounded.stats().refused == static_cast<std::uint64_t>(refused));
}

CY_TEST(WriteBehind_CoalescesDirtyRecordsAndSurvivesOutages) {
    auto backend = std::make_shared<InMemoryDb>();
    AsyncDbOptions options;
    options.flushIntervalUs = 100'000;
    auto db = std::make_unique<AsyncDbService>(backend, options);

    // 120 ticks; every tick ten entities change and are marked dirty. Counted in ticks, not in
    // seconds: a loaded machine runs fewer than 60 ticks a second, and the pump does not catch up.
    int tick = 0;
    const std::int64_t startUs = cytest::nowUs();
    REQUIRE(cytest::pumpUntil(
        30'000,
        [&](std::int64_t now) {
            if (tick < 120) {
                ++tick;
                for (int e = 0; e < 10; ++e) {
                    db->writeBehind("entities", "e" + std::to_string(e), bytes("tick" + std::to_string(tick)));
                }
            }
            db->pump(now);
        },
        [&] { return tick == 120; }));
    // At most one write per record per flush interval, plus the final flush.
    const std::int64_t flushIntervals = (cytest::nowUs() - startUs) / options.flushIntervalUs + 2;
    std::vector<std::uint8_t> peeked;
    db->writeBehind("entities", "e0", bytes("newest"));
    CHECK(db->peekDirty("entities", "e0", peeked) && text(peeked) == "newest");
    bool flushed = false;
    db->flush([&](Status s) { flushed = s.ok(); });
    CHECK(await(*db, [&] { return flushed; }));
    AsyncDbStats stats = db->stats();
    std::printf("    %llu dirty marks became %llu database writes\n",
                static_cast<unsigned long long>(stats.writeBehindRequests),
                static_cast<unsigned long long>(stats.writeBehindWrites));
    CHECK(stats.writeBehindRequests == 1201);
    // One write per record per flush (about 20 flushes when the 120 ticks take two seconds).
    CHECK(stats.writeBehindWrites >= 10);
    CHECK_MSG(stats.writeBehindWrites <= static_cast<std::uint64_t>(10 * flushIntervals),
              std::to_string(stats.writeBehindWrites) + " writes for " + std::to_string(flushIntervals) + " flushes");
    CHECK(text(backend->get("entities", "e0").value().value) == "newest");
    CHECK(text(backend->get("entities", "e9").value().value) == "tick120");
    CHECK(!db->peekDirty("entities", "e0", peeked));
    CHECK(db->idle());

    // The database goes away: nothing is lost, the records stay dirty and are written when it returns.
    backend->setUnavailable(true);
    db->writeBehind("entities", "e1", bytes("during-outage"));
    flushed = true;
    db->flush([&](Status s) { flushed = s.ok(); });
    CHECK(await(*db, [&] { return !flushed; }));
    CHECK(db->peekDirty("entities", "e1", peeked) && text(peeked) == "during-outage");
    CHECK(db->stats().writeBehindRetried == 1);
    backend->setUnavailable(false);
    db->flush([&](Status s) { flushed = s.ok(); });
    CHECK(await(*db, [&] { return flushed; }));
    CHECK(text(backend->get("entities", "e1").value().value) == "during-outage");

    // A guarded record is refused once its guard no longer holds, and the owner is told.
    const std::uint64_t leaseVersion = backend->putCas("leases", "e2", kNoVersion, bytes("node1")).value();
    std::string rejectedKey;
    ErrorCode rejectedReason = ErrorCode::Ok;
    db->onWriteBehindError = [&](const std::string &, const std::string &key, ErrorCode reason) {
        rejectedKey = key;
        rejectedReason = reason;
    };
    db->writeBehind("entities", "e2", bytes("guarded-ok"), DbGuard{"leases", "e2", leaseVersion});
    db->flush();
    CHECK(await(*db, [&] { return db->idle(); }));
    CHECK(text(backend->get("entities", "e2").value().value) == "guarded-ok");
    CHECK(backend->putCas("leases", "e2", leaseVersion, bytes("node2")).ok()); // the lease moves on
    db->writeBehind("entities", "e2", bytes("guarded-late"), DbGuard{"leases", "e2", leaseVersion});
    db->flush();
    CHECK(await(*db, [&] { return !rejectedKey.empty(); }));
    CHECK(rejectedKey == "e2" && rejectedReason == ErrorCode::LeaseLost);
    CHECK(text(backend->get("entities", "e2").value().value) == "guarded-ok");
    CHECK(db->stats().writeBehindRejected == 1);

    // Shutting down writes what is still dirty.
    db->writeBehind("entities", "e3", bytes("at-shutdown"));
    db.reset();
    CHECK(text(backend->get("entities", "e3").value().value) == "at-shutdown");
}

// ---------------------------------------------------------------------------------------------------
// Leases
// ---------------------------------------------------------------------------------------------------

CY_TEST(Lease_AnIsolatedNodeCannotOverwriteTheNewOwner) {
    auto backend = std::make_shared<InMemoryDb>(); // one database, two servers
    auto dbA = std::make_shared<AsyncDbService>(backend);
    auto dbB = std::make_shared<AsyncDbService>(backend);
    LeaseConfig config;
    config.durationUs = 200'000;
    DistributedLease nodeA(dbA, 1, config);
    DistributedLease nodeB(dbB, 2, config);
    TimeUs now = 1'000'000;

    const auto acquire = [&](DistributedLease &node, AsyncDbService &db, TimeUs at) {
        std::optional<Result<LeaseToken>> result;
        node.acquire("entity/7", at, [&](Result<LeaseToken> r) { result = std::move(r); });
        CHECK(await(db, [&] { return result.has_value(); }));
        return result.value_or(Result<LeaseToken>{ErrorCode::Timeout});
    };
    const auto write = [&](DistributedLease &node, AsyncDbService &db, const LeaseToken &token, std::string_view value) {
        std::optional<Status> result;
        node.guardedPut(token, "entities", "7", bytes(value), [&](Status s) { result = s; });
        CHECK(await(db, [&] { return result.has_value(); }));
        return result.value_or(Status{ErrorCode::Timeout});
    };
    const auto stored = [&] { return text(backend->get("entities", "7").value().value); };

    // Node A takes the entity.
    Result<LeaseToken> a = acquire(nodeA, *dbA, now);
    REQUIRE(a.ok());
    CHECK(a->holder == 1 && a->epoch == 1 && a->expiresAtUs == now + 200'000);
    CHECK(acquire(nodeB, *dbB, now).code() == ErrorCode::LeaseLost); // held and alive: B cannot have it
    CHECK(write(nodeA, *dbA, *a, "state by A").ok());

    // Renewing changes the fencing token: the old one is dead.
    std::optional<Result<LeaseToken>> renewed;
    nodeA.renew(*a, now + 100'000, [&](Result<LeaseToken> r) { renewed = std::move(r); });
    CHECK(await(*dbA, [&] { return renewed.has_value(); }));
    REQUIRE(renewed.has_value() && renewed->ok());
    const LeaseToken aRenewed = renewed->value();
    CHECK(aRenewed.epoch == 1 && aRenewed.version > a->version && aRenewed.expiresAtUs == now + 300'000);
    CHECK(write(nodeA, *dbA, *a, "with the old token").code() == ErrorCode::LeaseLost);
    CHECK(write(nodeA, *dbA, aRenewed, "state by A, renewed").ok());

    // Network partition: A is cut off from the mesh and stops renewing. Its lease runs out.
    now += 500'000;
    Result<LeaseToken> b = acquire(nodeB, *dbB, now);
    REQUIRE(b.ok());
    CHECK(b->holder == 2 && b->epoch == 2); // a new holder: a new epoch

    // A still believes it owns the entity. The database knows better.
    CHECK(write(nodeA, *dbA, aRenewed, "late write by A").code() == ErrorCode::LeaseLost);
    CHECK(stored() == "state by A, renewed");
    CHECK(write(nodeB, *dbB, *b, "state by B").ok());
    CHECK(write(nodeA, *dbA, aRenewed, "even later write by A").code() == ErrorCode::LeaseLost);
    CHECK(stored() == "state by B");
    std::optional<Result<LeaseToken>> lateRenew;
    nodeA.renew(aRenewed, now, [&](Result<LeaseToken> r) { lateRenew = std::move(r); });
    CHECK(await(*dbA, [&] { return lateRenew.has_value(); }));
    CHECK(lateRenew.has_value() && lateRenew->code() == ErrorCode::LeaseLost);
    std::optional<Status> lateRelease;
    nodeA.release(aRenewed, [&](Status s) { lateRelease = s; });
    CHECK(await(*dbA, [&] { return lateRelease.has_value(); }));
    CHECK(lateRelease.has_value() && lateRelease->code() == ErrorCode::LeaseLost);
    CHECK(acquire(nodeA, *dbA, now).code() == ErrorCode::LeaseLost); // and cannot take it back while B is alive

    // A handoff transfers the lease in one step: B stops being able to write the moment node 3 can.
    std::optional<Result<LeaseToken>> transferred;
    nodeB.transfer(*b, 3, now, [&](Result<LeaseToken> r) { transferred = std::move(r); });
    CHECK(await(*dbB, [&] { return transferred.has_value(); }));
    REQUIRE(transferred.has_value() && transferred->ok());
    CHECK(transferred->value().holder == 3 && transferred->value().epoch == 3);
    CHECK(write(nodeB, *dbB, *b, "B after the transfer").code() == ErrorCode::LeaseLost);
    DistributedLease nodeC(dbB, 3, config);
    CHECK(write(nodeC, *dbB, transferred->value(), "state by node 3").ok());
    CHECK(stored() == "state by node 3");

    // The token survives a trip over the wire (it travels in the handoff commit).
    ByteWriter wire;
    transferred->value().write(wire);
    ByteReader reader(wire.view());
    LeaseToken decoded;
    CHECK(LeaseToken::read(reader, decoded));
    CHECK(decoded.resource == "entity/7" && decoded.holder == 3 && decoded.version == transferred->value().version);
}

CY_TEST(LeaseKeeper_RenewalDoesNotRejectQueuedSaves) {
    auto backend = std::make_shared<InMemoryDb>();
    auto db = std::make_shared<AsyncDbService>(backend);
    EntityLeaseKeeper keeper(db, 1);
    const NetEntityId entity = NetEntityId::make(1, 77);
    int rejected = 0;
    db->onWriteBehindError = [&](const std::string &, const std::string &, ErrorCode) { ++rejected; };
    bool owned = false;
    keeper.own(entity, 1'000'000, [&](Status s) { owned = s.ok(); });
    REQUIRE(await(*db, [&] { return owned; }));
    const std::uint64_t firstToken = keeper.tokenOf(entity)->version;

    EntityData data;
    data.state.position = {100.0, 0.0, 0.0};
    CHECK(keeper.save(entity, data).ok()); // queued under the first token
    keeper.renewAll(2'000'000);            // changes the token
    data.state.position = {200.0, 0.0, 0.0};
    CHECK(keeper.save(entity, data).ok()); // arrives while the renewal is in flight
    REQUIRE(await(*db, [&] { return keeper.tokenOf(entity) != nullptr && keeper.tokenOf(entity)->version != firstToken; }));
    data.state.position = {300.0, 0.0, 0.0};
    CHECK(keeper.save(entity, data).ok()); // under the renewed token
    bool flushed = false;
    db->flush([&](Status s) { flushed = s.ok(); });
    REQUIRE(await(*db, [&] { return flushed && db->idle(); }));
    CHECK(rejected == 0); // none of the three saves was mistaken for a write from a lost lease
    EntityData stored;
    REQUIRE(EntityLeaseKeeper::decodeEntity(
        backend->get("cynodyr.entities", EntityLeaseKeeper::keyOf(entity)).value().value, stored));
    CHECK(stored.state.position.x == 300.0);
    CHECK(keeper.holds(entity) && keeper.tokenOf(entity)->expiresAtUs == 2'000'000 + LeaseConfig{}.durationUs);

    // A keeper destroyed with requests in flight leaves nothing dangling behind it.
    {
        EntityLeaseKeeper shortLived(db, 2);
        shortLived.own(NetEntityId::make(2, 1), 1'000'000);
        shortLived.renewAll(1'000'000);
    }
    REQUIRE(await(*db, [&] { return db->idle(); }));
}

// ---------------------------------------------------------------------------------------------------
// WalFileDb
// ---------------------------------------------------------------------------------------------------

namespace {

using Model = std::map<std::string, DbRecord>; // "table\nkey" -> record

Model contentsOf(IDatabaseBackend &db) {
    Model model;
    for (const char *table : {"players", "inv", "torn", "late"}) {
        const auto entries = db.query(table, "", 100'000); // kept alive for the loop
        if (!entries.ok()) {
            continue;
        }
        for (const DbEntry &entry : entries.value()) {
            model[std::string(table) + "\n" + entry.key] = entry.record;
        }
    }
    return model;
}

} // namespace

CY_TEST(Wal_RecoversExactlyAfterACrash) {
    TempDir dir("wal");
    Model expected;
    std::uint64_t highestVersion = 0;
    std::size_t transactions = 0;
    {
        auto opened = WalFileDb::open(dir.path);
        REQUIRE(opened.ok());
        WalFileDb &db = *opened.value();
        CHECK(db.recovery().walTransactions == 0 && db.recordCount() == 0);
        for (int i = 0; i < 300; ++i) {
            const std::string key = "p" + std::to_string(i % 40);
            highestVersion = db.putCas("players", key, kAnyVersion, bytes("state " + std::to_string(i))).value();
            ++transactions;
        }
        for (int i = 0; i < 30; ++i) { // trades: two writes and a delete, atomically
            const std::vector<DbOp> trade{DbOp::put("inv", "a" + std::to_string(i), kAnyVersion, bytes("gold")),
                                          DbOp::put("inv", "b" + std::to_string(i), kAnyVersion, bytes("sword")),
                                          DbOp::del("players", "p" + std::to_string(i))};
            CHECK(db.batchTransaction(trade).ok());
            ++transactions;
        }
        CHECK(db.batchTransaction(std::vector<DbOp>{DbOp::check("inv", "a0", kAnyVersion)}).ok()); // writes nothing
        expected = contentsOf(db);
        CHECK(expected.size() == 10 + 60);
        // The process dies here: no clean shutdown, no compaction.
    }
    {
        auto reopened = WalFileDb::open(dir.path);
        REQUIRE(reopened.ok());
        WalFileDb &db = *reopened.value();
        CHECK(contentsOf(db) == expected); // every value and every version
        CHECK(db.recovery().walTransactions == transactions && !db.recovery().tailDiscarded);
        // Versions keep growing from where they were: none is handed out twice.
        const std::uint64_t next = db.putCas("late", "first", kNoVersion, bytes("after recovery")).value();
        CHECK(next > highestVersion + 60);
        // One more trade, which the next crash will tear.
        const std::vector<DbOp> torn{DbOp::put("torn", "a", kNoVersion, bytes("half")),
                                     DbOp::put("torn", "b", kNoVersion, bytes("half"))};
        expected = contentsOf(db);
        CHECK(db.batchTransaction(torn).ok());
    }
    // Power loss in the middle of the last record: its end never reached the disk.
    const std::filesystem::path wal = dir.path / "wal.cyn";
    const auto fullSize = std::filesystem::file_size(wal);
    std::filesystem::resize_file(wal, fullSize - 7);
    {
        auto reopened = WalFileDb::open(dir.path);
        REQUIRE(reopened.ok());
        WalFileDb &db = *reopened.value();
        CHECK(db.recovery().tailDiscarded && db.recovery().discardedBytes > 0);
        // The torn trade is gone entirely: not one of its two records, and nothing else is missing.
        CHECK(db.get("torn", "a").code() == ErrorCode::NotFound);
        CHECK(db.get("torn", "b").code() == ErrorCode::NotFound);
        CHECK(contentsOf(db) == expected);
        CHECK(db.putCas("late", "second", kNoVersion, bytes("appended after the tear")).ok());
        expected = contentsOf(db);
    }
    {
        // A flipped bit inside the last record: the checksum catches it.
        auto reopened = WalFileDb::open(dir.path);
        REQUIRE(reopened.ok());
        CHECK(contentsOf(*reopened.value()) == expected && !reopened.value()->recovery().tailDiscarded);
        const std::vector<DbOp> doomed{DbOp::put("torn", "c", kNoVersion, bytes("corrupted in place")),
                                       DbOp::put("torn", "d", kNoVersion, bytes("corrupted in place"))};
        CHECK(reopened.value()->batchTransaction(doomed).ok());
    }
    {
        std::fstream file(wal, std::ios::in | std::ios::out | std::ios::binary);
        REQUIRE(file.good());
        file.seekg(-20, std::ios::end);
        char byte = 0;
        file.get(byte);
        file.seekp(-20, std::ios::end);
        file.put(static_cast<char>(byte ^ 0x40));
        file.close();
        std::ofstream garbage(wal, std::ios::app | std::ios::binary); // and some junk after it
        garbage << "not a record at all";
    }
    {
        auto reopened = WalFileDb::open(dir.path);
        REQUIRE(reopened.ok());
        WalFileDb &db = *reopened.value();
        CHECK(db.recovery().tailDiscarded);
        CHECK(db.get("torn", "c").code() == ErrorCode::NotFound && db.get("torn", "d").code() == ErrorCode::NotFound);
        CHECK(contentsOf(db) == expected);

        // Compaction: the store moves to a snapshot, the log starts again from nothing.
        CHECK(db.walBytes() > 0);
        CHECK(db.compact().ok());
        CHECK(db.walBytes() == 0 && std::filesystem::file_size(wal) == 0);
        CHECK(std::filesystem::exists(dir.path / "snapshot.cyn"));
        for (int i = 0; i < 5; ++i) {
            CHECK(db.putCas("late", "post" + std::to_string(i), kNoVersion, bytes("after compaction")).ok());
        }
        expected = contentsOf(db);
    }
    {
        // A compaction that died half way left its temporary file behind: it is ignored.
        std::ofstream leftover(dir.path / "snapshot.tmp", std::ios::binary);
        leftover << "half a snapshot";
    }
    {
        auto reopened = WalFileDb::open(dir.path);
        REQUIRE(reopened.ok());
        WalFileDb &db = *reopened.value();
        CHECK(contentsOf(db) == expected);
        CHECK(db.recovery().snapshotRecords == expected.size() - 5 && db.recovery().walTransactions == 5);
        CHECK(!std::filesystem::exists(dir.path / "snapshot.tmp"));
        // Automatic compaction keeps the log bounded.
        WalOptions bounded;
        bounded.compactAfterBytes = 4096;
        reopened.value().reset();
        auto small = WalFileDb::open(dir.path, bounded);
        REQUIRE(small.ok());
        for (int i = 0; i < 400; ++i) {
            CHECK(small.value()->putCas("players", "busy", kAnyVersion, bytes(std::string(64, 'x'))).ok());
        }
        CHECK(small.value()->walBytes() <= 4096 + 256);
        expected = contentsOf(*small.value());
    }
    {
        // Durable to the disk itself, and still the same contract.
        WalOptions full;
        full.sync = WalOptions::Sync::Full;
        auto reopened = WalFileDb::open(dir.path, full);
        REQUIRE(reopened.ok());
        CHECK(contentsOf(*reopened.value()) == expected);
        CHECK(reopened.value()->putCas("late", "fsync", kNoVersion, bytes("on the platter")).ok());
        CHECK(reopened.value()->flush().ok());
    }
    {
        // A snapshot that fails its checksum is never loaded as if it were good.
        std::fstream file(dir.path / "snapshot.cyn", std::ios::in | std::ios::out | std::ios::binary);
        REQUIRE(file.good());
        file.seekp(20, std::ios::beg);
        file.put('!');
        file.close();
        CHECK(WalFileDb::open(dir.path).code() == ErrorCode::Corrupted);
    }
}

CY_TEST(Wal_ThroughTheAsyncServiceSurvivesARestart) {
    TempDir dir("wal_async");
    {
        auto backend = WalFileDb::open(dir.path);
        REQUIRE(backend.ok());
        AsyncDbService db(backend.value());
        int done = 0;
        for (int i = 0; i < 50; ++i) {
            db.batchTransaction({DbOp::put("inv", "a" + std::to_string(i), kNoVersion, bytes("gold")),
                                 DbOp::put("inv", "b" + std::to_string(i), kNoVersion, bytes("sword"))},
                                [&](Status s, std::size_t) { done += s.ok() ? 1 : 0; });
            db.writeBehind("players", "p" + std::to_string(i % 5), bytes("pos " + std::to_string(i)));
        }
        CHECK(await(db, [&] { return done == 50; }));
        // Destroyed without an explicit flush: shutdown writes the dirty records.
    }
    auto reopened = WalFileDb::open(dir.path);
    REQUIRE(reopened.ok());
    CHECK(reopened.value()->query("inv", "", 1000).value().size() == 100);
    CHECK(text(reopened.value()->get("players", "p4").value().value) == "pos 49");
    CHECK(reopened.value()->query("players", "", 1000).value().size() == 5);
}

// ---------------------------------------------------------------------------------------------------
// The lease follows the entity through a mesh handoff
// ---------------------------------------------------------------------------------------------------

CY_NET_TEST(Mesh_HandoffTransfersTheLeaseAndRollsBackOnDatabaseFailure) {
    cytest::Network network(transport);
    cytest::Endpoint layerClientEnd = network.make("layer-clients");
    cytest::Endpoint layerMeshEnd = network.make("layer-mesh");
    auto layerResult = ReplicationLayer::create(layerClientEnd.backend, layerMeshEnd.backend);
    REQUIRE(layerResult.ok());
    ReplicationLayer &layer = *layerResult.value();
    REQUIRE(layer.listenClients(layerClientEnd.listenSpec()).ok());
    REQUIRE(layer.listenMesh(layerMeshEnd.listenSpec()).ok());

    auto database = std::make_shared<InMemoryDb>(); // the one database both nodes write to
    database->setLatency(std::chrono::milliseconds(2));
    struct Node {
        cytest::Endpoint end;
        std::unique_ptr<SimNode> sim;
        std::shared_ptr<AsyncDbService> db;
        std::unique_ptr<EntityLeaseKeeper> keeper;
        int acquired{0};
        int aborted{0};
    };
    std::vector<std::unique_ptr<Node>> nodes;
    LeaseConfig leaseConfig;
    leaseConfig.durationUs = 30'000'000;
    for (NodeId id = 1; id <= 2; ++id) {
        auto node = std::make_unique<Node>();
        node->end = network.make("node" + std::to_string(id));
        SimNodeConfig config;
        config.nodeId = id;
        config.handoffRetryUs = 200'000;
        auto created = SimNode::create(node->end.backend, config);
        REQUIRE(created.ok());
        node->sim = std::move(created).value();
        node->db = std::make_shared<AsyncDbService>(database);
        node->keeper = std::make_unique<EntityLeaseKeeper>(node->db, id, leaseConfig);
        Node *raw = node.get();
        // The two lines that tie the database to the mesh:
        raw->sim->callbacks.preCommit = [raw](NetEntityId entity, NodeId to, AuthorityHandoff::PreCommitDone done) {
            raw->keeper->preCommit(entity, to, raw->sim->world().find(entity)->data, monotonicNowUs(), std::move(done));
        };
        raw->sim->callbacks.onEntityAcquired = [raw](NetEntityId entity, NodeId, std::span<const std::uint8_t> extra) {
            raw->acquired += raw->keeper->adopt(entity, extra) ? 1 : 0;
        };
        raw->sim->callbacks.onHandoffFinished = [raw](NetEntityId, NodeId, bool committed) {
            raw->aborted += committed ? 0 : 1;
        };
        REQUIRE(node->sim->connect(layerMeshEnd.id, layerMeshEnd.address()).ok());
        nodes.push_back(std::move(node));
    }
    Node &n1 = *nodes[0];
    Node &n2 = *nodes[1];

    NetEntityId entity{};
    double targetX = 0.0;
    int doubleAuthorities = 0;
    const auto step = [&](std::int64_t now) {
        layer.tick(now);
        for (auto &node : nodes) {
            node->db->pump(now); // database callbacks first, on the tick thread
            node->sim->tick(now, [&](Tick) {
                NetEntity *e = node->sim->world().find(entity);
                if (e == nullptr || !node->sim->isAuthoritative(entity)) {
                    return;
                }
                if (e->data.state.position.x < targetX) { // 2 m per tick
                    node->sim->world().mutate(entity, [](EntityData &d) { d.state.position.x += 200.0; });
                }
                (void)node->keeper->save(entity, e->data); // write-behind, guarded by the lease
            });
        }
        doubleAuthorities += n1.sim->isAuthoritative(entity) && n2.sim->isAuthoritative(entity) ? 1 : 0;
    };

    REQUIRE(cytest::pumpUntil(10'000, step, [&] { return layer.nodes().size() == 2; }));
    // Two zones of 1 km (centimetres, Z up) that share the face x = 1000 m.
    REQUIRE(layer.addZone({{0, 0, -50'000}, {100'000, 100'000, 50'000}}, 1).ok());
    REQUIRE(layer.addZone({{100'000, 0, -50'000}, {200'000, 100'000, 50'000}}, 2).ok());
    REQUIRE(cytest::pumpUntil(5000, step, [&] { return !n1.sim->zones().empty() && !n2.sim->zones().empty(); }));

    // A persistent entity on node 1, which takes its lease before simulating it.
    EntityData data;
    data.flags = EntityFlags::Persistent;
    data.state.position = {90'000.0, 50'000.0, 0.0}; // 100 m from the border
    data.state.payload = bytes("inventory: 1 sword");
    entity = n1.sim->spawn(data).id;
    targetX = 90'000.0;
    bool owned = false;
    n1.keeper->own(entity, monotonicNowUs(), [&](Status s) { owned = s.ok(); });
    REQUIRE(cytest::pumpUntil(5000, step, [&] { return owned; }));
    CHECK(n1.keeper->holds(entity) && !n2.keeper->holds(entity));
    const LeaseToken tokenOfNode1 = *n1.keeper->tokenOf(entity);
    CHECK(tokenOfNode1.holder == 1 && tokenOfNode1.epoch == 1);

    // --- The database goes down while the entity crosses the border -----------------------------------
    database->setUnavailable(true);
    targetX = 101'000.0; // 10 m into node 2's zone
    REQUIRE(cytest::pumpUntil(10'000, step, [&] { return n1.aborted >= 2; }));
    // The durable step failed, so the handoff was rolled back, twice: node 1 still simulates the
    // entity and still holds its lease; node 2 never did.
    CHECK(n1.sim->isAuthoritative(entity) && !n2.sim->isAuthoritative(entity));
    CHECK(n1.keeper->holds(entity) && !n2.keeper->holds(entity));
    CHECK(n1.sim->handoff().stats().committed == 0 && n2.sim->handoff().stats().acquired == 0);
    CHECK(layer.authorityOf(entity) == 1);

    // --- The database returns: the next attempt goes through --------------------------------------------
    database->setUnavailable(false);
    REQUIRE(cytest::pumpUntil(10'000, step, [&] {
        return n2.sim->isAuthoritative(entity) && n2.keeper->holds(entity) && n1.sim->handoff().stats().completed == 1;
    }));
    CHECK(!n1.sim->isAuthoritative(entity) && !n1.keeper->holds(entity));
    CHECK(n2.acquired == 1);
    CHECK(layer.authorityOf(entity) == 2);
    const LeaseToken tokenOfNode2 = *n2.keeper->tokenOf(entity);
    CHECK(tokenOfNode2.holder == 2 && tokenOfNode2.epoch == 2 && tokenOfNode2.version > tokenOfNode1.version);
    CHECK_MSG(doubleAuthorities == 0, std::to_string(doubleAuthorities));
    std::printf("    handoff with database flush and lease transfer: %.1f ms\n",
                n1.sim->handoff().stats().lastLatencyMs);

    // The entity was saved at the instant of the handoff, by node 1, under its lease.
    targetX = 110'000.0;
    REQUIRE(cytest::pumpUntil(10'000, step, [&] {
        const NetEntity *e = n2.sim->world().find(entity);
        return e != nullptr && e->data.state.position.x >= 110'000.0;
    }));
    bool flushed = false;
    n2.db->flush([&](Status s) { flushed = s.ok(); });
    REQUIRE(cytest::pumpUntil(5000, step, [&] { return flushed; }));
    EntityData saved;
    REQUIRE(EntityLeaseKeeper::decodeEntity(
        database->get("cynodyr.entities", EntityLeaseKeeper::keyOf(entity)).value().value, saved));
    CHECK(saved.state.position.x == 110'000.0); // node 2's state, written under node 2's lease
    CHECK(text(saved.state.payload) == "inventory: 1 sword");

    // --- Split-brain: node 1 lost the mesh and still tries to write the entity ----------------------------
    EntityData stale = saved;
    stale.state.position.x = -100.0;
    stale.state.payload = bytes("inventory: 99 swords");
    std::optional<Status> lateWrite;
    n1.keeper->lease().guardedPut(tokenOfNode1, "cynodyr.entities", EntityLeaseKeeper::keyOf(entity),
                                  EntityLeaseKeeper::encodeEntity(stale), [&](Status s) { lateWrite = s; });
    REQUIRE(cytest::pumpUntil(5000, step, [&] { return lateWrite.has_value(); }));
    CHECK(lateWrite->code() == ErrorCode::LeaseLost);
    CHECK(n1.keeper->save(entity, stale).code() == ErrorCode::PermissionDenied); // and it knows it has no lease
    REQUIRE(EntityLeaseKeeper::decodeEntity(
        database->get("cynodyr.entities", EntityLeaseKeeper::keyOf(entity)).value().value, saved));
    CHECK(saved.state.position.x == 110'000.0 && text(saved.state.payload) == "inventory: 1 sword");

    for (auto &node : nodes) {
        node->sim.reset();
        node->keeper.reset();
        node->db.reset();
        node->end.shutdown();
    }
    layerResult.value().reset();
    layerClientEnd.shutdown();
    layerMeshEnd.shutdown();
}

CY_TEST_MAIN()
