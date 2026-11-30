#include <cynodyr/database/DatabaseBackend.h>

#include <set>
#include <utility>

namespace cynodyr {

Result<DbRecord> MemoryStore::get(std::string_view table, std::string_view key) const {
    const auto t = tables_.find(table);
    if (t == tables_.end()) {
        return ErrorCode::NotFound;
    }
    const auto r = t->second.find(key);
    if (r == t->second.end()) {
        return ErrorCode::NotFound;
    }
    return r->second;
}

Status MemoryStore::validate(std::span<const DbOp> ops, std::size_t *failedIndex) const {
    std::set<std::pair<std::string_view, std::string_view>> written;
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const DbOp &op = ops[i];
        const auto fail = [&](ErrorCode code) {
            if (failedIndex != nullptr) {
                *failedIndex = i;
            }
            return Status{code};
        };
        if (op.type != DbOp::Type::Check && !written.emplace(op.table, op.key).second) {
            return fail(ErrorCode::InvalidArgument); // one write per record and per transaction
        }
        std::uint64_t current = kNoVersion;
        if (const auto t = tables_.find(op.table); t != tables_.end()) {
            if (const auto r = t->second.find(op.key); r != t->second.end()) {
                current = r->second.version;
            }
        }
        if (op.type == DbOp::Type::Delete && current == kNoVersion) {
            return fail(op.expectedVersion == kAnyVersion || op.expectedVersion == kNoVersion ? ErrorCode::NotFound
                                                                                              : ErrorCode::VersionConflict);
        }
        if (op.expectedVersion != kAnyVersion && op.expectedVersion != current) {
            return fail(ErrorCode::VersionConflict);
        }
    }
    return {};
}

Status MemoryStore::apply(std::span<const DbOp> ops, std::size_t *failedIndex, std::vector<AppliedWrite> *applied) {
    if (const Status status = validate(ops, failedIndex); !status) {
        return status;
    }
    for (const DbOp &op : ops) {
        if (op.type == DbOp::Type::Put) {
            DbRecord &record = tables_[op.table][op.key];
            record.value = op.value;
            record.version = ++sequence_;
            if (applied != nullptr) {
                applied->push_back({op.type, &op, record.version});
            }
        } else if (op.type == DbOp::Type::Delete) {
            const auto t = tables_.find(op.table);
            t->second.erase(t->second.find(op.key));
            ++sequence_; // a delete consumes a version too: nothing is ever reused
            if (applied != nullptr) {
                applied->push_back({op.type, &op, 0});
            }
        }
    }
    return {};
}

void MemoryStore::replayPut(std::string_view table, std::string_view key, std::uint64_t version,
                            std::span<const std::uint8_t> value) {
    auto t = tables_.find(table);
    if (t == tables_.end()) {
        t = tables_.emplace(std::string(table), Table{}).first;
    }
    auto r = t->second.find(key);
    if (r == t->second.end()) {
        r = t->second.emplace(std::string(key), DbRecord{}).first;
    }
    r->second.value.assign(value.begin(), value.end());
    r->second.version = version;
}

void MemoryStore::replayDelete(std::string_view table, std::string_view key) {
    const auto t = tables_.find(table);
    if (t == tables_.end()) {
        return;
    }
    const auto r = t->second.find(key);
    if (r != t->second.end()) {
        t->second.erase(r);
    }
}

std::vector<DbEntry> MemoryStore::query(std::string_view table, std::string_view keyPrefix, std::size_t limit) const {
    std::vector<DbEntry> out;
    const auto t = tables_.find(table);
    if (t == tables_.end()) {
        return out;
    }
    for (auto r = t->second.lower_bound(keyPrefix); r != t->second.end() && out.size() < limit; ++r) {
        if (std::string_view(r->first).substr(0, keyPrefix.size()) != keyPrefix) {
            break;
        }
        out.push_back({r->first, r->second});
    }
    return out;
}

std::size_t MemoryStore::recordCount() const noexcept {
    std::size_t count = 0;
    for (const auto &[name, table] : tables_) {
        count += table.size();
    }
    return count;
}

void MemoryStore::clear() {
    tables_.clear();
    sequence_ = 0;
}

void MemoryStore::forEach(
    const std::function<void(const std::string &, const std::string &, const DbRecord &)> &fn) const {
    for (const auto &[name, table] : tables_) {
        for (const auto &[key, record] : table) {
            fn(name, key, record);
        }
    }
}

} // namespace cynodyr
