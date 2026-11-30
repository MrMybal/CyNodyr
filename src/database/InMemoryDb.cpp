#include <cynodyr/database/InMemoryDb.h>

#include <thread>

namespace cynodyr {

ErrorCode InMemoryDb::enter() {
    operations_.fetch_add(1, std::memory_order_relaxed);
    const std::int64_t latency = latencyUs_.load(std::memory_order_relaxed);
    if (latency > 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(latency));
    }
    if (unavailable_.load(std::memory_order_relaxed)) {
        return ErrorCode::Unavailable;
    }
    std::size_t pending = failNext_.load(std::memory_order_relaxed);
    while (pending > 0) {
        if (failNext_.compare_exchange_weak(pending, pending - 1)) {
            return static_cast<ErrorCode>(failCode_.load(std::memory_order_relaxed));
        }
    }
    return ErrorCode::Ok;
}

Result<DbRecord> InMemoryDb::get(std::string_view table, std::string_view key) {
    if (const ErrorCode fault = enter(); fault != ErrorCode::Ok) {
        return fault;
    }
    std::lock_guard lock(mutex_);
    return store_.get(table, key);
}

Result<std::uint64_t> InMemoryDb::putCas(std::string_view table, std::string_view key, std::uint64_t expectedVersion,
                                         std::span<const std::uint8_t> value) {
    if (const ErrorCode fault = enter(); fault != ErrorCode::Ok) {
        return fault;
    }
    const DbOp op = DbOp::put(std::string(table), std::string(key), expectedVersion, {value.begin(), value.end()});
    std::lock_guard lock(mutex_);
    std::vector<MemoryStore::AppliedWrite> applied;
    if (const Status status = store_.apply(std::span<const DbOp>(&op, 1), nullptr, &applied); !status) {
        return status;
    }
    writes_.fetch_add(1, std::memory_order_relaxed);
    return applied.front().version;
}

Status InMemoryDb::del(std::string_view table, std::string_view key, std::uint64_t expectedVersion) {
    if (const ErrorCode fault = enter(); fault != ErrorCode::Ok) {
        return fault;
    }
    const DbOp op = DbOp::del(std::string(table), std::string(key), expectedVersion);
    std::lock_guard lock(mutex_);
    const Status status = store_.apply(std::span<const DbOp>(&op, 1));
    writes_.fetch_add(status.ok() ? 1 : 0, std::memory_order_relaxed);
    return status;
}

Status InMemoryDb::batchTransaction(std::span<const DbOp> ops, std::size_t *failedIndex) {
    if (const ErrorCode fault = enter(); fault != ErrorCode::Ok) {
        return fault;
    }
    std::lock_guard lock(mutex_);
    const Status status = store_.apply(ops, failedIndex);
    writes_.fetch_add(status.ok() ? 1 : 0, std::memory_order_relaxed);
    return status;
}

Result<std::vector<DbEntry>> InMemoryDb::query(std::string_view table, std::string_view keyPrefix, std::size_t limit) {
    if (const ErrorCode fault = enter(); fault != ErrorCode::Ok) {
        return fault;
    }
    std::lock_guard lock(mutex_);
    return store_.query(table, keyPrefix, limit);
}

Status InMemoryDb::flush() {
    const ErrorCode fault = enter();
    return fault == ErrorCode::Ok ? Status{} : Status{fault};
}

std::size_t InMemoryDb::recordCount() const {
    std::lock_guard lock(mutex_);
    return store_.recordCount();
}

} // namespace cynodyr
