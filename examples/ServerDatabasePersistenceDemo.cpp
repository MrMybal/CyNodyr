#include "TraceSession.h"

// The server database layer on the built-in crash-safe file backend: an atomic trade, a refused
// duplication, a write-behind cache, a lease that fences off a stale server, and a restart.
// No network involved: this example needs no transport backend.
//
//   CyNodyrServerDatabasePersistenceDemo

#include <cynodyr/CyNodyr.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>

using namespace cynodyr;

namespace {

std::vector<std::uint8_t> bytes(std::string_view text) { return {text.begin(), text.end()}; }
std::string text(const std::vector<std::uint8_t> &value) { return {value.begin(), value.end()}; }

/// What a game does every tick: run the database callbacks that are ready. It never waits; this
/// example only loops because it has nothing else to simulate meanwhile.
template <class Done>
void tickUntil(AsyncDbService &db, Done &&done) {
    while (!done()) {
        db.pump(monotonicNowUs());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

} // namespace

int main() {
    cynodyr::support::TraceSession trace;
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / "cynodyr_database_demo";
    std::error_code ec;
    std::filesystem::remove_all(directory, ec);
    bool ok = true;
    {
        auto backend = WalFileDb::open(directory).value();
        auto db = std::make_shared<AsyncDbService>(backend);
        std::printf("database: %s in %s\n\n", std::string(backend->name()).c_str(), directory.string().c_str());

        // --- Two inventories ---------------------------------------------------------------------------
        int pending = 2;
        std::uint64_t aliceVersion = 0;
        std::uint64_t bobVersion = 0;
        db->putCas("inv", "alice", kNoVersion, bytes("sword"), [&](Result<std::uint64_t> r) {
            aliceVersion = r.value();
            --pending;
        });
        db->putCas("inv", "bob", kNoVersion, bytes("100 gold"), [&](Result<std::uint64_t> r) {
            bobVersion = r.value();
            --pending;
        });
        tickUntil(*db, [&] { return pending == 0; });

        // --- A trade: both inventories change, or neither ------------------------------------------------
        std::optional<Status> trade;
        db->batchTransaction({DbOp::put("inv", "alice", aliceVersion, bytes("100 gold")),
                              DbOp::put("inv", "bob", bobVersion, bytes("sword"))},
                             [&](Status status, std::size_t) { trade = status; });
        tickUntil(*db, [&] { return trade.has_value(); });
        std::printf("trade alice<->bob:            %s\n", std::string(toString(trade->code())).c_str());

        // --- The same trade replayed by a second server that read the old inventories ---------------------
        std::optional<Status> replay;
        db->batchTransaction({DbOp::put("inv", "alice", aliceVersion, bytes("100 gold")),
                              DbOp::put("inv", "carol", kNoVersion, bytes("sword"))},
                             [&](Status status, std::size_t) { replay = status; });
        tickUntil(*db, [&] { return replay.has_value(); });
        std::printf("duplicate of the sword:       %s (the item exists once)\n",
                    std::string(toString(replay->code())).c_str());
        ok = ok && trade->ok() && replay->code() == ErrorCode::VersionConflict;

        // --- Write-behind: a position saved 600 times costs one write --------------------------------------
        for (int tick = 0; tick < 600; ++tick) {
            db->writeBehind("positions", "alice", bytes("x=" + std::to_string(tick)));
        }
        bool flushed = false;
        db->flush([&](Status) { flushed = true; });
        tickUntil(*db, [&] { return flushed; });
        const AsyncDbStats stats = db->stats();
        std::printf("write-behind:                 %llu saves -> %llu database write(s)\n",
                    static_cast<unsigned long long>(stats.writeBehindRequests),
                    static_cast<unsigned long long>(stats.writeBehindWrites));

        // --- A lease: the stale server is fenced off by the database ---------------------------------------
        LeaseConfig leaseConfig;
        leaseConfig.durationUs = 200'000;
        DistributedLease node1(db, 1, leaseConfig);
        DistributedLease node2(db, 2, leaseConfig);
        TimeUs now = monotonicNowUs();
        std::optional<Result<LeaseToken>> first;
        node1.acquire("entity/boss", now, [&](Result<LeaseToken> r) { first = std::move(r); });
        tickUntil(*db, [&] { return first.has_value(); });
        now += 1'000'000; // node 1 loses the network and stops renewing; a second later...
        std::optional<Result<LeaseToken>> second;
        node2.acquire("entity/boss", now, [&](Result<LeaseToken> r) { second = std::move(r); });
        tickUntil(*db, [&] { return second.has_value(); });
        std::optional<Status> lateWrite;
        node1.guardedPut(first->value(), "entities", "boss", bytes("hp=1 (stale)"), [&](Status s) { lateWrite = s; });
        std::optional<Status> goodWrite;
        node2.guardedPut(second->value(), "entities", "boss", bytes("hp=5000"), [&](Status s) { goodWrite = s; });
        tickUntil(*db, [&] { return lateWrite.has_value() && goodWrite.has_value(); });
        std::printf("lease: node 2 took over (epoch %llu); node 1's late write: %s; node 2's write: %s\n",
                    static_cast<unsigned long long>(second->value().epoch),
                    std::string(toString(lateWrite->code())).c_str(), std::string(toString(goodWrite->code())).c_str());
        ok = ok && lateWrite->code() == ErrorCode::LeaseLost && goodWrite->ok();
        std::printf("\n*** the server process stops here ***\n\n");
    }
    {
        auto backend = WalFileDb::open(directory).value();
        const WalRecoveryInfo &recovery = backend->recovery();
        std::printf("restart: %zu transactions replayed from the log, %zu records\n", recovery.walTransactions,
                    backend->recordCount());
        const std::string alice = text(backend->get("inv", "alice").value().value);
        const std::string bob = text(backend->get("inv", "bob").value().value);
        const std::string boss = text(backend->get("entities", "boss").value().value);
        const std::string position = text(backend->get("positions", "alice").value().value);
        std::printf("alice: %s   bob: %s   boss: %s   alice's position: %s\n", alice.c_str(), bob.c_str(), boss.c_str(),
                    position.c_str());
        ok = ok && alice == "100 gold" && bob == "sword" && boss == "hp=5000" && position == "x=599" &&
             backend->get("inv", "carol").code() == ErrorCode::NotFound;
    }
    std::filesystem::remove_all(directory, ec);
    std::printf("\n%s\n", ok ? "all as expected" : "UNEXPECTED RESULT");
    return ok ? 0 : 1;
}
