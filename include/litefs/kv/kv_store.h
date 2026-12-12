// Transactional key/value store interface.
//
// The API mirrors the subset of FoundationDB semantics that the metadata layer
// relies on, which keeps the door open for a distributed backend:
//
//   * transactions are optimistic: conflicts are detected at commit time from
//     an explicit read set;
//   * `get` adds a read conflict, `snapshotGet` deliberately does not (used for
//     bulk scans and for reads that must not abort under contention);
//   * a range scan can be taken as a snapshot scan for the same reason.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "litefs/common/status.h"

namespace litefs::kv {

using Version = uint64_t;

struct KeyValue {
  std::string key;
  std::string value;
};

class Transaction {
 public:
  virtual ~Transaction() = default;

  // Conflict-checked point read.
  virtual Result<std::optional<std::string>> get(std::string_view key) = 0;

  // Point read that does not participate in conflict detection.
  virtual Result<std::optional<std::string>> snapshotGet(std::string_view key) = 0;

  virtual Status put(std::string_view key, std::string_view value) = 0;
  virtual Status del(std::string_view key) = 0;

  // Turns a previously taken snapshot read into a conflict-checked read.
  virtual Status addReadConflict(std::string_view key) = 0;

  // Scans [begin, end) in key order.  `limit` of 0 means "no limit".  When
  // `snapshot` is false the range is added to the read conflict set.
  virtual Result<std::vector<KeyValue>> scan(std::string_view begin, std::string_view end,
                                             size_t limit, bool snapshot) = 0;

  // Returns kConflict when another transaction modified a key this transaction
  // read; the caller may then retry on a fresh snapshot.
  virtual Status commit() = 0;

  // Drops buffered writes and restarts from a fresh snapshot, keeping the
  // transaction object (and its retry loop) reusable.
  virtual void reset() = 0;

  [[nodiscard]] virtual Version snapshotVersion() const = 0;
};

class Store {
 public:
  virtual ~Store() = default;

  virtual Result<std::unique_ptr<Transaction>> begin(bool read_only = false) = 0;

  // Makes everything committed so far durable and reclaims log space.
  virtual Status checkpoint() = 0;

  // Makes everything committed so far durable without rewriting the log.
  virtual Status sync() = 0;

  [[nodiscard]] virtual Version lastVersion() const = 0;
};

}  // namespace litefs::kv
