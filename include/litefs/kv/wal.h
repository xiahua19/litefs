// Append-only write-ahead log with CRC32C-framed records.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "litefs/common/status.h"

namespace litefs::kv {

// Record framing: [u32 crc32c][u32 payload_size][payload].
//
// The payload of a transaction batch is:
//   [u64 version][u32 op_count] then per operation
//   [u8 op][u32 key_size][key][u32 value_size][value]
// where op is 1 for put and 2 for delete.
class Wal {
 public:
  explicit Wal(std::string path);
  ~Wal();

  Wal(const Wal&) = delete;
  Wal& operator=(const Wal&) = delete;

  // Opens (creating if needed) the log.  `truncate` discards existing content.
  Status open(bool truncate);
  Status close();

  // Appends one already-encoded payload.  Durability is the caller's business:
  // group commit appends several records and calls sync() once.
  Status append(std::string_view payload);
  Status sync();

  // Drops everything beyond `size` bytes; used to undo a partially written
  // record so that later appends stay recoverable.
  Status truncateTo(uint64_t size);

  // Replays every intact record.  A torn or corrupt tail record ends the
  // replay and is reported through `truncated_tail`.
  static Status replay(const std::string& path,
                       const std::function<Status(uint64_t version, std::string_view payload)>& fn,
                       bool* truncated_tail);

  // Builds the payload of a transaction batch.
  static std::string encodeBatch(
      uint64_t version, const std::vector<std::pair<std::string, std::optional<std::string>>>& ops);

  [[nodiscard]] uint64_t sizeBytes() const noexcept { return size_bytes_; }

 private:
  std::string path_;
  int fd_{-1};
  uint64_t size_bytes_{0};
};

}  // namespace litefs::kv
