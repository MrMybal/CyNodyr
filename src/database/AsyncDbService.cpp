#include <cynodyr/database/AsyncDbService.h>
#include "Trace.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace cynodyr {

namespace {

using Completion = std::function<void()>;
/// Runs on the worker; returns what pump() must run on the tick thread (may be empty).
using Job = std::function<Completion(IDatabaseBackend &)>;

struct DirtyRecord {
    std::vector<std::uint8_t> value;
    std::optional<DbGuard> guard;
    std::uint64_t generation{0};
};

using RecordKey = std::pair<std::string, std::string>;

} // namespace

struct AsyncDbService::Impl {
    std::shared_ptr<IDatabaseBackend> backend;
    AsyncDbOptions options;

    mutable std::mutex mutex;
    std::condition_variable wake;
    std::deque<Job> queues[3];
    std::deque<Completion> completions;
    std::map<RecordKey, DirtyRecord> dirty;
    /// Records being flushed: still served by peekDirty until the write is acknowledged.
    std::map<RecordKey, DirtyRecord> flushing;
    std::uint64_t generation{0};
    bool running{false}; // the worker is executing a job
    bool stopping{false};
    bool flushQueued{false};
    AsyncDbStats stats;
    TimeUs lastFlushUs{0};
    bool flushTimerStarted{false};
    std::thread worker;

    [[nodiscard]] std::size_t queued() const { return queues[0].size() + queues[1].size() + queues[2].size(); }

    bool submit(Job job, DbPriority priority) {
        {
            std::lock_guard lock(mutex);
            if (stopping || queued() >= options.maxQueued) {
                ++stats.refused;
                CYNODYR_COUNT(dbRefused, 1);
                return false;
            }
            queues[static_cast<std::size_t>(priority)].push_back(std::move(job));
            ++stats.submitted;
            CYNODYR_COUNT(dbSubmitted, 1);
            CYNODYR_VALUE(dbQueueDepth, queued());
            stats.maxQueueDepth = std::max(stats.maxQueueDepth, queued());
        }
        wake.notify_one();
        return true;
    }

    /// Times one backend call (worker thread).
    template <class Fn>
    auto timed(Fn &&fn) {
        CYNODYR_SCOPE("AsyncDbService::BackendCall");
        const auto start = std::chrono::steady_clock::now();
        auto result = fn();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::lock_guard lock(mutex);
        stats.worstBackendMs = std::max(stats.worstBackendMs, ms);
        return result;
    }

    void run() {
        CYNODYR_THREAD("DatabaseWorker");
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [&] { return stopping || queued() > 0; });
            Job job;
            for (auto &queue : queues) {
                if (!queue.empty()) {
                    job = std::move(queue.front());
                    queue.pop_front();
                    break;
                }
            }
            if (!job) {
                if (stopping) {
                    return;
                }
                continue;
            }
            running = true;
            lock.unlock();
            Completion completion;
            {
                CYNODYR_SCOPE("AsyncDbService::Job");
                completion = job(*backend);
                CYNODYR_COUNT(dbCompleted, 1);
            }
            lock.lock();
            running = false;
            ++stats.completed;
            if (completion) {
                completions.push_back(std::move(completion));
            }
        }
    }

    /// The write-behind flush, as one job: writes every record that was dirty when it started.
    Job makeFlushJob(std::function<void(Status)> done, std::function<void(const std::string &, const std::string &, ErrorCode)> *onError) {
        return [this, done = std::move(done), onError](IDatabaseBackend &db) -> Completion {
            std::map<RecordKey, DirtyRecord> batch;
            {
                std::lock_guard lock(mutex);
                flushQueued = false;
                batch.swap(dirty);
                flushing = batch; // readers keep seeing the values until they are stored
            }
            Status first;
            std::vector<std::pair<RecordKey, ErrorCode>> rejected;
            for (auto &[key, record] : batch) {
                Status status;
                if (record.guard) {
                    // The write and the proof that the writer is still entitled to it, atomically.
                    const DbOp ops[2] = {DbOp::check(record.guard->table, record.guard->key, record.guard->version),
                                         DbOp::put(key.first, key.second, kAnyVersion, record.value)};
                    status = timed([&] { return db.batchTransaction(ops); });
                } else {
                    status = timed([&] { return db.putCas(key.first, key.second, kAnyVersion, record.value); }).status();
                }
                std::lock_guard lock(mutex);
                flushing.erase(key);
                if (status) {
                    ++stats.writeBehindWrites;
                    continue;
                }
                if (first.ok()) {
                    first = status; // report the first failure
                }
                const bool transient = status.code() == ErrorCode::Unavailable || status.code() == ErrorCode::Timeout ||
                                       status.code() == ErrorCode::IoError;
                if (transient && !stopping) {
                    // The database is down: the value stays dirty, unless a newer one arrived meanwhile.
                    ++stats.writeBehindRetried;
                    dirty.emplace(key, std::move(record));
                } else {
                    ++stats.writeBehindRejected;
                    rejected.emplace_back(key, status.code() == ErrorCode::VersionConflict && record.guard
                                                   ? ErrorCode::LeaseLost
                                                   : status.code());
                }
            }
            return [done, onError, first, rejected = std::move(rejected)] {
                if (*onError) {
                    for (const auto &[key, reason] : rejected) {
                        (*onError)(key.first, key.second, reason);
                    }
                }
                if (done) {
                    done(first);
                }
            };
        };
    }
};

AsyncDbService::AsyncDbService(std::shared_ptr<IDatabaseBackend> backend, const AsyncDbOptions &options)
    : impl_(std::make_unique<Impl>()) {
    impl_->backend = std::move(backend);
    impl_->options = options;
    impl_->worker = std::thread([impl = impl_.get()] { impl->run(); });
}

AsyncDbService::~AsyncDbService() { shutdown(); }

IDatabaseBackend &AsyncDbService::backend() noexcept { return *impl_->backend; }

void AsyncDbService::get(std::string table, std::string key, std::function<void(Result<DbRecord>)> callback,
                         DbPriority priority) {
    CYNODYR_SCOPE("AsyncDbService::get");
    Impl *impl = impl_.get();
    const bool accepted = impl->submit(
        [impl, table = std::move(table), key = std::move(key), callback](IDatabaseBackend &db) -> Completion {
            auto result = impl->timed([&] { return db.get(table, key); });
            if (!result && result.code() != ErrorCode::NotFound) {
                std::lock_guard lock(impl->mutex);
                ++impl->stats.failed;
            }
            return [callback, result = std::move(result)]() mutable {
                if (callback) {
                    callback(std::move(result));
                }
            };
        },
        priority);
    if (!accepted && callback) {
        std::lock_guard lock(impl->mutex);
        impl->completions.push_back([callback] { callback(ErrorCode::BufferFull); });
    }
}

void AsyncDbService::putCas(std::string table, std::string key, std::uint64_t expectedVersion,
                            std::vector<std::uint8_t> value, std::function<void(Result<std::uint64_t>)> callback,
                            DbPriority priority) {
    CYNODYR_SCOPE("AsyncDbService::putCas");
    Impl *impl = impl_.get();
    const bool accepted = impl->submit(
        [impl, table = std::move(table), key = std::move(key), expectedVersion, value = std::move(value),
         callback](IDatabaseBackend &db) -> Completion {
            const auto result = impl->timed([&] { return db.putCas(table, key, expectedVersion, value); });
            if (!result) {
                std::lock_guard lock(impl->mutex);
                ++impl->stats.failed;
            }
            return [callback, result] {
                if (callback) {
                    callback(result);
                }
            };
        },
        priority);
    if (!accepted && callback) {
        std::lock_guard lock(impl->mutex);
        impl->completions.push_back([callback] { callback(ErrorCode::BufferFull); });
    }
}

void AsyncDbService::del(std::string table, std::string key, std::uint64_t expectedVersion,
                         std::function<void(Status)> callback, DbPriority priority) {
    Impl *impl = impl_.get();
    const bool accepted = impl->submit(
        [impl, table = std::move(table), key = std::move(key), expectedVersion, callback](IDatabaseBackend &db) -> Completion {
            const Status status = impl->timed([&] { return db.del(table, key, expectedVersion); });
            if (!status) {
                std::lock_guard lock(impl->mutex);
                ++impl->stats.failed;
            }
            return [callback, status] {
                if (callback) {
                    callback(status);
                }
            };
        },
        priority);
    if (!accepted && callback) {
        std::lock_guard lock(impl->mutex);
        impl->completions.push_back([callback] { callback(Status{ErrorCode::BufferFull}); });
    }
}

void AsyncDbService::batchTransaction(std::vector<DbOp> ops, std::function<void(Status, std::size_t)> callback,
                                      DbPriority priority) {
    CYNODYR_SCOPE("AsyncDbService::batchTransaction");
    Impl *impl = impl_.get();
    const bool accepted = impl->submit(
        [impl, ops = std::move(ops), callback](IDatabaseBackend &db) -> Completion {
            std::size_t failedIndex = 0;
            const Status status = impl->timed([&] { return db.batchTransaction(ops, &failedIndex); });
            if (!status) {
                std::lock_guard lock(impl->mutex);
                ++impl->stats.failed;
            }
            return [callback, status, failedIndex] {
                if (callback) {
                    callback(status, failedIndex);
                }
            };
        },
        priority);
    if (!accepted && callback) {
        std::lock_guard lock(impl->mutex);
        impl->completions.push_back([callback] { callback(Status{ErrorCode::BufferFull}, 0); });
    }
}

void AsyncDbService::query(std::string table, std::string keyPrefix, std::size_t limit,
                           std::function<void(Result<std::vector<DbEntry>>)> callback, DbPriority priority) {
    Impl *impl = impl_.get();
    const bool accepted = impl->submit(
        [impl, table = std::move(table), keyPrefix = std::move(keyPrefix), limit, callback](IDatabaseBackend &db) -> Completion {
            auto result = impl->timed([&] { return db.query(table, keyPrefix, limit); });
            if (!result) {
                std::lock_guard lock(impl->mutex);
                ++impl->stats.failed;
            }
            return [callback, result = std::move(result)]() mutable {
                if (callback) {
                    callback(std::move(result));
                }
            };
        },
        priority);
    if (!accepted && callback) {
        std::lock_guard lock(impl->mutex);
        impl->completions.push_back([callback] { callback(ErrorCode::BufferFull); });
    }
}

void AsyncDbService::writeBehind(std::string table, std::string key, std::vector<std::uint8_t> value,
                                 std::optional<DbGuard> guard) {
    CYNODYR_SCOPE("AsyncDbService::writeBehind");
    std::lock_guard lock(impl_->mutex);
    ++impl_->stats.writeBehindRequests;
    DirtyRecord &record = impl_->dirty[RecordKey{std::move(table), std::move(key)}];
    record.value = std::move(value);
    record.guard = std::move(guard);
    record.generation = ++impl_->generation;
}

bool AsyncDbService::peekDirty(const std::string &table, const std::string &key, std::vector<std::uint8_t> &value) const {
    std::lock_guard lock(impl_->mutex);
    const RecordKey recordKey{table, key};
    auto it = impl_->dirty.find(recordKey);
    if (it == impl_->dirty.end()) {
        it = impl_->flushing.find(recordKey);
        if (it == impl_->flushing.end()) {
            return false;
        }
    }
    value = it->second.value;
    return true;
}

void AsyncDbService::flush(std::function<void(Status)> done, DbPriority priority) {
    CYNODYR_SCOPE("AsyncDbService::flush");
    Impl *impl = impl_.get();
    {
        std::lock_guard lock(impl->mutex);
        impl->flushQueued = true;
    }
    if (!impl->submit(impl->makeFlushJob(done, &onWriteBehindError), priority)) {
        std::lock_guard lock(impl->mutex);
        impl->flushQueued = false;
        if (done) {
            impl->completions.push_back([done] { done(Status{ErrorCode::BufferFull}); });
        }
    }
}

std::size_t AsyncDbService::pump(TimeUs now, std::size_t maxCallbacks) {
    CYNODYR_SCOPE("AsyncDbService::pump");
    Impl *impl = impl_.get();
    std::deque<Completion> ready;
    bool flushDue = false;
    {
        std::lock_guard lock(impl->mutex);
        if (maxCallbacks >= impl->completions.size()) {
            ready.swap(impl->completions);
        } else {
            for (std::size_t i = 0; i < maxCallbacks; ++i) {
                ready.push_back(std::move(impl->completions.front()));
                impl->completions.pop_front();
            }
        }
        if (!impl->flushTimerStarted) {
            impl->flushTimerStarted = true;
            impl->lastFlushUs = now;
        }
        if (!impl->dirty.empty() && !impl->flushQueued && !impl->stopping &&
            now - impl->lastFlushUs >= impl->options.flushIntervalUs) {
            impl->lastFlushUs = now;
            flushDue = true;
        }
    }
    if (flushDue) {
        flush();
    }
    for (Completion &completion : ready) {
        completion();
    }
    return ready.size();
}

bool AsyncDbService::idle() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->queued() == 0 && !impl_->running && impl_->completions.empty() && impl_->dirty.empty() &&
           impl_->flushing.empty();
}

AsyncDbStats AsyncDbService::stats() const {
    std::lock_guard lock(impl_->mutex);
    AsyncDbStats stats = impl_->stats;
    stats.queueDepth = impl_->queued();
    stats.dirty = impl_->dirty.size();
    return stats;
}

void AsyncDbService::shutdown() {
    CYNODYR_SCOPE("AsyncDbService::shutdown");
    Impl *impl = impl_.get();
    if (!impl->worker.joinable()) {
        return;
    }
    bool flushFirst = false;
    {
        std::lock_guard lock(impl->mutex);
        flushFirst = impl->options.flushOnShutdown && !impl->dirty.empty() && !impl->stopping;
    }
    if (flushFirst) {
        flush();
    }
    {
        std::lock_guard lock(impl->mutex);
        impl->stopping = true;
    }
    impl->wake.notify_all();
    impl->worker.join();
}

} // namespace cynodyr
