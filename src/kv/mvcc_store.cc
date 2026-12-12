#include "litefs/kv/mvcc_store.h"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <iterator>
#include <utility>

#include "litefs/common/bytes.h"
#include "litefs/common/crc32c.h"
#include "litefs/common/file_util.h"
#include "litefs/common/log.h"

namespace litefs::kv {
namespace {

constexpr std::string_view kCheckpointMagic = "LFCKPT01";
constexpr std::string_view kCheckpointFile = "checkpoint";
constexpr std::string_view kLogFile = "wal.log";
constexpr std::string_view kOldLogFile = "wal.old";
constexpr uint8_t kOpPut = 1;
constexpr uint8_t kOpDelete = 2;

std::string joinPath(const std::string& directory, std::string_view name) {
  std::string path = directory;
  if (!path.empty() && path.back() != '/') {
    path.push_back('/');
  }
  path.append(name);
  return path;
}

}  // namespace

// ---------------------------------------------------------------------------
// MvccStore
// ---------------------------------------------------------------------------

MvccStore::MvccStore(MvccStoreOptions options) : options_(std::move(options)) {}

MvccStore::~MvccStore() {
  close();
}

Status MvccStore::open() {
  if (open_) {
    return Status::invalidArgument("store is already open");
  }
  if (options_.directory.empty()) {
    return Status::invalidArgument("store directory is empty");
  }
  LITEFS_RETURN_IF_ERROR(makeDirectories(options_.directory));
  LITEFS_RETURN_IF_ERROR(loadCheckpoint());
  LITEFS_RETURN_IF_ERROR(replayLog(joinPath(options_.directory, kOldLogFile)));
  LITEFS_RETURN_IF_ERROR(replayLog(joinPath(options_.directory, kLogFile)));

  wal_ = std::make_unique<Wal>(joinPath(options_.directory, kLogFile));
  LITEFS_RETURN_IF_ERROR(wal_->open(/*truncate=*/false));
  open_ = true;
  LITEFS_LOG(Info, "kv store opened: version=%llu keys=%llu",
             static_cast<unsigned long long>(last_version_.load()),
             static_cast<unsigned long long>(stats().live_keys));
  return Status::success();
}

void MvccStore::close() {
  if (!open_) {
    return;
  }
  open_ = false;
  if (wal_ != nullptr) {
    static_cast<void>(wal_->close());
    wal_.reset();
  }
}

Version MvccStore::lastVersion() const {
  return last_version_.load(std::memory_order_acquire);
}

MvccStoreStats MvccStore::stats() const {
  MvccStoreStats stats;
  stats.commits = commits_.load(std::memory_order_relaxed);
  stats.conflicts = conflicts_.load(std::memory_order_relaxed);
  stats.checkpoints = checkpoints_.load(std::memory_order_relaxed);
  stats.wal_bytes = wal_ != nullptr ? wal_->sizeBytes() : 0;
  {
    std::shared_lock<std::shared_mutex> lock(map_mutex_);
    stats.live_keys = map_.size();
  }
  return stats;
}

Result<std::unique_ptr<Transaction>> MvccStore::begin(bool read_only) {
  if (!open_) {
    return Status::invalidArgument("store is not open");
  }
  return std::unique_ptr<Transaction>(new MvccTransaction(*this, read_only));
}

Status MvccStore::sync() {
  if (!open_) {
    return Status::invalidArgument("store is not open");
  }
  std::lock_guard<std::mutex> guard(commit_mutex_);
  return wal_->sync();
}

void MvccStore::registerSnapshot(Version version) {
  std::lock_guard<std::mutex> guard(snapshots_mutex_);
  active_snapshots_.insert(version);
}

void MvccStore::unregisterSnapshot(Version version) {
  std::lock_guard<std::mutex> guard(snapshots_mutex_);
  const auto range = active_snapshots_.equal_range(version);
  if (range.first != range.second) {
    active_snapshots_.erase(range.first);
  }
}

Version MvccStore::minActiveSnapshot() const {
  std::lock_guard<std::mutex> guard(snapshots_mutex_);
  if (active_snapshots_.empty()) {
    return last_version_.load(std::memory_order_acquire);
  }
  return *active_snapshots_.begin();
}

bool MvccStore::validateLocked(const MvccTransaction& txn) const {
  for (const auto& key : txn.read_keys_) {
    const auto it = map_.find(key);
    if (it != map_.end() && !it->second.empty() && it->second.front().version > txn.snapshot_) {
      return false;
    }
  }
  for (const auto& range : txn.read_ranges_) {
    for (auto it = map_.lower_bound(range.first); it != map_.end() && it->first < range.second;
         ++it) {
      if (!it->second.empty() && it->second.front().version > txn.snapshot_) {
        return false;
      }
    }
  }
  return true;
}

bool MvccStore::conflictsWithBatch(const MvccTransaction& txn,
                                   const std::set<std::string, std::less<>>& written) {
  for (const auto& key : txn.read_keys_) {
    if (written.find(key) != written.end()) {
      return true;
    }
  }
  for (const auto& range : txn.read_ranges_) {
    for (auto it = written.lower_bound(range.first); it != written.end() && *it < range.second;
         ++it) {
      return true;
    }
  }
  return false;
}

void MvccStore::pruneChainLocked(Chain& chain) {
  if (chain.size() <= 1) {
    return;
  }
  const Version min_active = minActiveSnapshot();
  size_t keep = chain.size();
  for (size_t i = 0; i < chain.size(); ++i) {
    if (chain[i].version <= min_active) {
      keep = i + 1;
      break;
    }
  }
  if (keep < chain.size()) {
    chain.resize(keep);
  }
}

void MvccStore::applyLocked(const MvccTransaction& txn, Version version) {
  for (const auto& [key, value] : txn.writes_) {
    auto [it, inserted] = map_.try_emplace(key);
    Chain& chain = it->second;
    chain.insert(chain.begin(), VersionedValue{version, !value.has_value(), value.value_or("")});
    pruneChainLocked(chain);
    if (chain.size() == 1 && chain.front().tombstone &&
        chain.front().version <= minActiveSnapshot()) {
      // No live snapshot can observe the deletion any more.
      map_.erase(it);
    }
  }
}

Status MvccStore::commitTransaction(MvccTransaction* txn) {
  std::shared_ptr<CommitBatch> batch;
  bool leader = false;
  {
    std::lock_guard<std::mutex> guard(pending_mutex_);
    if (pending_ == nullptr) {
      pending_ = std::make_shared<CommitBatch>();
      leader = true;
    }
    batch = pending_;
    batch->transactions.push_back(txn);
  }

  if (!leader) {
    std::unique_lock<std::mutex> lock(batch->mutex);
    batch->cv.wait(lock, [&batch] { return batch->done; });
    return txn->commit_status_;
  }

  {
    // Take the commit lock *before* freezing the batch: while the previous
    // batch is being made durable, followers keep joining this one, so a
    // single fsync covers all of them.
    std::lock_guard<std::mutex> guard(commit_mutex_);
    {
      std::lock_guard<std::mutex> pending_guard(pending_mutex_);
      pending_.reset();
    }
    processBatch(*batch);
  }

  {
    std::lock_guard<std::mutex> lock(batch->mutex);
    batch->done = true;
  }
  batch->cv.notify_all();
  return txn->commit_status_;
}

void MvccStore::processBatch(CommitBatch& batch) {
  struct Accepted {
    MvccTransaction* txn;
    Version version;
  };
  std::vector<Accepted> accepted;
  Version next_version = last_version_.load(std::memory_order_acquire);
  std::set<std::string, std::less<>> batch_writes;

  {
    std::unique_lock<std::shared_mutex> lock(map_mutex_);
    for (auto* txn : batch.transactions) {
      if (txn->read_only_ || txn->writes_.empty()) {
        txn->commit_status_ = Status::success();
        continue;
      }
      if (!validateLocked(*txn) || conflictsWithBatch(*txn, batch_writes)) {
        txn->commit_status_ = Status::conflict("transaction conflicts with a concurrent commit");
        conflicts_.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      ++next_version;
      accepted.push_back(Accepted{txn, next_version});
      for (const auto& write : txn->writes_) {
        batch_writes.insert(write.first);
      }
    }
  }

  if (accepted.empty()) {
    return;
  }

  // Append the whole batch to the log, then make it durable with one fsync.
  size_t appended = 0;
  Status log_status = Status::success();
  const uint64_t log_size_before = wal_->sizeBytes();
  for (; appended < accepted.size(); ++appended) {
    const auto& entry = accepted[appended];
    log_status = wal_->append(Wal::encodeBatch(entry.version, entry.txn->writeSet()));
    if (!log_status.ok()) {
      break;
    }
  }
  if (!log_status.ok()) {
    // Undo the partially written record so that later appends stay readable.
    const Status truncated = wal_->truncateTo(log_size_before);
    if (!truncated.ok()) {
      LITEFS_LOG(Error, "failed to truncate the log after a write error: %s",
                 truncated.toString().c_str());
    }
  } else if (options_.sync_on_commit) {
    log_status = wal_->sync();
  }

  {
    std::unique_lock<std::shared_mutex> lock(map_mutex_);
    Version published = last_version_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < appended; ++i) {
      applyLocked(*accepted[i].txn, accepted[i].version);
      published = accepted[i].version;
    }
    last_version_.store(published, std::memory_order_release);
  }

  commits_.fetch_add(appended, std::memory_order_relaxed);
  for (size_t i = 0; i < accepted.size(); ++i) {
    accepted[i].txn->commit_status_ =
        i < appended ? (log_status.ok() ? Status::success() : log_status) : log_status;
  }
}

Status MvccStore::checkpoint() {
  if (!open_) {
    return Status::invalidArgument("store is not open");
  }
  std::lock_guard<std::mutex> guard(commit_mutex_);

  std::string entries;
  uint32_t count = 0;
  Version version = 0;
  {
    std::shared_lock<std::shared_mutex> lock(map_mutex_);
    version = last_version_.load(std::memory_order_acquire);
    for (const auto& [key, chain] : map_) {
      if (chain.empty() || chain.front().tombstone) {
        continue;
      }
      const VersionedValue& newest = chain.front();
      putFixed32(entries, static_cast<uint32_t>(key.size()));
      entries.append(key);
      putFixed64(entries, newest.version);
      putFixed32(entries, static_cast<uint32_t>(newest.value.size()));
      entries.append(newest.value);
      ++count;
    }
  }

  std::string file;
  file.append(kCheckpointMagic);
  putFixed64(file, version);
  putFixed32(file, count);
  file.append(entries);
  putFixed32(file, crc32c(asBytes(file)));

  LITEFS_RETURN_IF_ERROR(writeFileAtomically(joinPath(options_.directory, kCheckpointFile), file));

  // Rotate the log: everything it holds is now covered by the checkpoint.
  const std::string log_path = joinPath(options_.directory, kLogFile);
  const std::string old_path = joinPath(options_.directory, kOldLogFile);
  if (::rename(log_path.c_str(), old_path.c_str()) != 0 && errno != ENOENT) {
    return Status::ioError(errnoMessage(("rename " + log_path).c_str()));
  }
  LITEFS_RETURN_IF_ERROR(wal_->close());
  wal_ = std::make_unique<Wal>(log_path);
  LITEFS_RETURN_IF_ERROR(wal_->open(/*truncate=*/true));
  static_cast<void>(removeFileIfExists(old_path));

  checkpoints_.fetch_add(1, std::memory_order_relaxed);
  return Status::success();
}

Status MvccStore::loadCheckpoint() {
  std::string contents;
  const std::string path = joinPath(options_.directory, kCheckpointFile);
  if (!fileExists(path)) {
    return Status::success();
  }
  LITEFS_RETURN_IF_ERROR(readFileToString(path, &contents));
  if (contents.size() < kCheckpointMagic.size() + 12 + 4) {
    return Status::corruption("checkpoint is truncated");
  }
  const std::string_view body(contents.data(), contents.size() - 4);
  if (crc32c(asBytes(body)) != getFixed32(contents, contents.size() - 4)) {
    return Status::corruption("checkpoint checksum mismatch");
  }
  if (body.substr(0, kCheckpointMagic.size()) != kCheckpointMagic) {
    return Status::corruption("checkpoint magic mismatch");
  }

  size_t offset = kCheckpointMagic.size();
  const Version version = getFixed64(body, offset);
  offset += 8;
  const uint32_t count = getFixed32(body, offset);
  offset += 4;

  Map recovered;
  for (uint32_t i = 0; i < count; ++i) {
    if (offset + 4 > body.size()) {
      return Status::corruption("checkpoint entry is truncated");
    }
    const uint32_t key_size = getFixed32(body, offset);
    offset += 4;
    if (offset + key_size + 8 + 4 > body.size()) {
      return Status::corruption("checkpoint entry is truncated");
    }
    std::string key(body.substr(offset, key_size));
    offset += key_size;
    const Version entry_version = getFixed64(body, offset);
    offset += 8;
    const uint32_t value_size = getFixed32(body, offset);
    offset += 4;
    if (offset + value_size > body.size()) {
      return Status::corruption("checkpoint entry is truncated");
    }
    std::string value(body.substr(offset, value_size));
    offset += value_size;

    Chain chain;
    chain.push_back(VersionedValue{entry_version, false, std::move(value)});
    recovered.emplace(std::move(key), std::move(chain));
  }

  map_ = std::move(recovered);
  last_version_.store(version, std::memory_order_release);
  return Status::success();
}

Status MvccStore::replayLog(const std::string& path) {
  bool truncated = false;
  Status status = Wal::replay(
      path,
      [this](uint64_t version, std::string_view payload) -> Status {
        if (version <= last_version_.load(std::memory_order_acquire)) {
          return Status::success();  // already covered by the checkpoint
        }
        size_t offset = 8;
        if (payload.size() < 12) {
          return Status::corruption("log record is too small");
        }
        const uint32_t op_count = getFixed32(payload, offset);
        offset += 4;
        for (uint32_t i = 0; i < op_count; ++i) {
          if (offset + 5 > payload.size()) {
            return Status::corruption("log operation is truncated");
          }
          const uint8_t op = static_cast<uint8_t>(payload[offset]);
          offset += 1;
          const uint32_t key_size = getFixed32(payload, offset);
          offset += 4;
          if (offset + key_size + 4 > payload.size()) {
            return Status::corruption("log operation is truncated");
          }
          std::string key(payload.substr(offset, key_size));
          offset += key_size;
          const uint32_t value_size = getFixed32(payload, offset);
          offset += 4;
          if (offset + value_size > payload.size()) {
            return Status::corruption("log operation is truncated");
          }
          std::string value(payload.substr(offset, value_size));
          offset += value_size;

          Chain& chain = map_[key];
          chain.insert(chain.begin(), VersionedValue{version, op == kOpDelete, std::move(value)});
          pruneChainLocked(chain);
        }
        last_version_.store(version, std::memory_order_release);
        return Status::success();
      },
      &truncated);
  if (!status.ok()) {
    return status;
  }
  if (truncated) {
    LITEFS_LOG(Warn, "ignoring a torn tail record in %s", path.c_str());
  }
  return Status::success();
}

// ---------------------------------------------------------------------------
// MvccTransaction
// ---------------------------------------------------------------------------

MvccTransaction::MvccTransaction(MvccStore& store, bool read_only)
    : store_(store), read_only_(read_only) {
  restartSnapshot();
}

MvccTransaction::~MvccTransaction() {
  if (registered_) {
    store_.unregisterSnapshot(snapshot_);
  }
}

void MvccTransaction::restartSnapshot() {
  if (registered_) {
    store_.unregisterSnapshot(snapshot_);
  }
  // Register before reading so that pruning cannot drop a version this
  // snapshot still needs.
  store_.registerSnapshot(store_.lastVersion());
  snapshot_ = store_.lastVersion();
  registered_ = true;
}

void MvccTransaction::reset() {
  writes_.clear();
  read_keys_.clear();
  read_ranges_.clear();
  restartSnapshot();
}

Result<std::optional<std::string>> MvccTransaction::readInternal(std::string_view key) {
  const auto pending = writes_.find(key);
  if (pending != writes_.end()) {
    return pending->second;
  }
  std::shared_lock<std::shared_mutex> lock(store_.map_mutex_);
  const auto it = store_.map_.find(key);
  if (it == store_.map_.end()) {
    return std::optional<std::string>();
  }
  for (const auto& versioned : it->second) {
    if (versioned.version <= snapshot_) {
      if (versioned.tombstone) {
        return std::optional<std::string>();
      }
      return std::optional<std::string>(versioned.value);
    }
  }
  return std::optional<std::string>();
}

Result<std::optional<std::string>> MvccTransaction::get(std::string_view key) {
  read_keys_.emplace(key);
  return readInternal(key);
}

Result<std::optional<std::string>> MvccTransaction::snapshotGet(std::string_view key) {
  return readInternal(key);
}

Status MvccTransaction::addReadConflict(std::string_view key) {
  read_keys_.emplace(key);
  return Status::success();
}

Status MvccTransaction::put(std::string_view key, std::string_view value) {
  if (read_only_) {
    return Status::invalidArgument("cannot write in a read-only transaction");
  }
  writes_[std::string(key)] = std::string(value);
  return Status::success();
}

Status MvccTransaction::del(std::string_view key) {
  if (read_only_) {
    return Status::invalidArgument("cannot write in a read-only transaction");
  }
  writes_[std::string(key)] = std::nullopt;
  return Status::success();
}

Result<std::vector<KeyValue>> MvccTransaction::scan(std::string_view begin, std::string_view end,
                                                    size_t limit, bool snapshot) {
  if (!snapshot) {
    read_ranges_.emplace_back(std::string(begin), std::string(end));
  }

  std::vector<KeyValue> entries;
  {
    std::shared_lock<std::shared_mutex> lock(store_.map_mutex_);
    for (auto it = store_.map_.lower_bound(begin); it != store_.map_.end() && it->first < end;
         ++it) {
      if (writes_.find(it->first) != writes_.end()) {
        continue;  // superseded by a buffered write
      }
      for (const auto& versioned : it->second) {
        if (versioned.version <= snapshot_) {
          if (!versioned.tombstone) {
            entries.push_back(KeyValue{it->first, versioned.value});
          }
          break;
        }
      }
    }
  }

  if (!writes_.empty()) {
    std::vector<KeyValue> pending;
    for (auto it = writes_.lower_bound(begin); it != writes_.end() && it->first < end; ++it) {
      if (it->second.has_value()) {
        pending.push_back(KeyValue{it->first, *it->second});
      }
    }
    if (!pending.empty()) {
      std::vector<KeyValue> merged;
      merged.reserve(entries.size() + pending.size());
      std::merge(entries.begin(), entries.end(), pending.begin(), pending.end(),
                 std::back_inserter(merged),
                 [](const KeyValue& left, const KeyValue& right) { return left.key < right.key; });
      entries = std::move(merged);
    }
  }

  if (limit > 0 && entries.size() > limit) {
    entries.resize(limit);
  }
  return entries;
}

Status MvccTransaction::commit() {
  return store_.commitTransaction(this);
}

std::vector<std::pair<std::string, std::optional<std::string>>> MvccTransaction::writeSet() const {
  std::vector<std::pair<std::string, std::optional<std::string>>> ops;
  ops.reserve(writes_.size());
  for (const auto& [key, value] : writes_) {
    ops.emplace_back(key, value);
  }
  return ops;
}

}  // namespace litefs::kv
