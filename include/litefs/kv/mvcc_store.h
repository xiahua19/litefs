// Single-node MVCC key/value store with optimistic transactions, a
// write-ahead log and periodic checkpoints.
//
// Design notes
//  * Values are versioned; a transaction reads from a fixed snapshot and
//    buffers its writes.  Commit validates the read set against the current
//    state, assigns one version per transaction, appends the transaction to
//    the WAL and only then publishes it in memory.
//  * Concurrent committers are grouped into batches (group commit) so that a
//    single fsync can make many transactions durable.
//  * Old versions are reclaimed as soon as no live snapshot can observe them.
#pragma once

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "litefs/kv/kv_store.h"
#include "litefs/kv/wal.h"

namespace litefs::kv {

struct MvccStoreOptions {
  std::string directory;
  // fsync the WAL before acknowledging a commit batch.
  bool sync_on_commit{true};
};

struct MvccStoreStats {
  uint64_t commits{0};
  uint64_t conflicts{0};
  uint64_t wal_bytes{0};
  uint64_t live_keys{0};
  uint64_t checkpoints{0};
};

class MvccTransaction;

class MvccStore final : public Store {
 public:
  explicit MvccStore(MvccStoreOptions options);
  ~MvccStore() override;

  MvccStore(const MvccStore&) = delete;
  MvccStore& operator=(const MvccStore&) = delete;

  // Creates the directory if needed and recovers the latest checkpoint plus
  // the write-ahead log.
  Status open();
  void close();

  Result<std::unique_ptr<Transaction>> begin(bool read_only = false) override;
  Status checkpoint() override;
  Status sync() override;
  [[nodiscard]] Version lastVersion() const override;
  [[nodiscard]] MvccStoreStats stats() const;

 private:
  struct VersionedValue {
    Version version{0};
    bool tombstone{false};
    std::string value;
  };
  // Newest version first.
  using Chain = std::vector<VersionedValue>;
  using Map = std::map<std::string, Chain, std::less<>>;

  struct CommitBatch {
    std::vector<MvccTransaction*> transactions;
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
  };

  friend class MvccTransaction;

  Status commitTransaction(MvccTransaction* txn);
  void processBatch(CommitBatch& batch);
  [[nodiscard]] bool validateLocked(const MvccTransaction& txn) const;
  // A batch validates every transaction against the state its predecessors in
  // the same batch produced, not just against the committed map.
  [[nodiscard]] static bool conflictsWithBatch(const MvccTransaction& txn,
                                               const std::set<std::string, std::less<>>& written);
  void applyLocked(const MvccTransaction& txn, Version version);
  void pruneChainLocked(Chain& chain);
  [[nodiscard]] Version minActiveSnapshot() const;
  void registerSnapshot(Version version);
  void unregisterSnapshot(Version version);

  Status loadCheckpoint();
  Status replayLog(const std::string& path);

  MvccStoreOptions options_;
  mutable std::shared_mutex map_mutex_;
  Map map_;
  std::atomic<Version> last_version_{0};

  // Serializes batch processing and checkpoints.
  std::mutex commit_mutex_;
  std::mutex pending_mutex_;
  std::shared_ptr<CommitBatch> pending_;

  std::unique_ptr<Wal> wal_;
  mutable std::mutex snapshots_mutex_;
  std::multiset<Version> active_snapshots_;

  std::atomic<uint64_t> commits_{0};
  std::atomic<uint64_t> conflicts_{0};
  std::atomic<uint64_t> checkpoints_{0};
  bool open_{false};
};

class MvccTransaction final : public Transaction {
 public:
  MvccTransaction(MvccStore& store, bool read_only);
  ~MvccTransaction() override;

  MvccTransaction(const MvccTransaction&) = delete;
  MvccTransaction& operator=(const MvccTransaction&) = delete;

  Result<std::optional<std::string>> get(std::string_view key) override;
  Result<std::optional<std::string>> snapshotGet(std::string_view key) override;
  Status put(std::string_view key, std::string_view value) override;
  Status del(std::string_view key) override;
  Status addReadConflict(std::string_view key) override;
  Result<std::vector<KeyValue>> scan(std::string_view begin, std::string_view end, size_t limit,
                                     bool snapshot) override;
  Status commit() override;
  void reset() override;
  [[nodiscard]] Version snapshotVersion() const override { return snapshot_; }

 private:
  friend class MvccStore;

  Result<std::optional<std::string>> readInternal(std::string_view key);
  void restartSnapshot();
  [[nodiscard]] std::vector<std::pair<std::string, std::optional<std::string>>> writeSet() const;

  MvccStore& store_;
  Version snapshot_{0};
  bool read_only_;
  bool registered_{false};
  Status commit_status_;

  std::map<std::string, std::optional<std::string>, std::less<>> writes_;
  std::unordered_set<std::string> read_keys_;
  std::vector<std::pair<std::string, std::string>> read_ranges_;
};

}  // namespace litefs::kv
