// Storage target: the server side of the storage layer.
//
// A target owns the chunks assigned to it.  The interface is deliberately free
// of any file or inode concept — it is addressed by (chunk id, offset) only —
// which is what lets a distributed implementation put a chain of targets
// behind it without the client noticing.
#pragma once

#include <cstdint>

#include "litefs/common/bytes.h"
#include "litefs/common/status.h"
#include "litefs/storage/chunk_id.h"

namespace litefs::storage {

using TargetId = uint32_t;

struct ChunkInfo {
  uint32_t length{0};
  uint32_t capacity{0};
};

struct WriteOptions {
  bool sync{false};
};

struct ReadOptions {
  bool verify_checksum{true};
};

class StorageTarget {
 public:
  virtual ~StorageTarget() = default;

  [[nodiscard]] virtual TargetId id() const = 0;

  // Maximum number of bytes a chunk can hold on this target.
  [[nodiscard]] virtual uint32_t chunkCapacity() const = 0;

  // Returns the stored length of a chunk; a missing chunk reads as empty.
  [[nodiscard]] virtual Result<ChunkInfo> queryChunk(const ChunkId& chunk) = 0;

  // Writes `data` at `offset` inside the chunk, creating it if needed.  Gaps
  // between the current length and `offset` read back as zeroes.
  virtual Status writeChunk(const ChunkId& chunk, uint32_t offset, ByteSpan data,
                            const WriteOptions& options) = 0;

  // Reads up to `out.size()` bytes; the result may be short when the chunk is
  // shorter than the requested range.
  [[nodiscard]] virtual Result<uint32_t> readChunk(const ChunkId& chunk, uint32_t offset,
                                                   MutableByteSpan out,
                                                   const ReadOptions& options) = 0;

  virtual Status truncateChunk(const ChunkId& chunk, uint32_t length) = 0;
  virtual Status removeChunk(const ChunkId& chunk) = 0;
  virtual Status syncChunk(const ChunkId& chunk) = 0;
};

}  // namespace litefs::storage
