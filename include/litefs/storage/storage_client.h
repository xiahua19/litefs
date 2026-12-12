// Storage client: the client side of the storage layer.
//
// The interface is addressed by (chunk id, offset, length) only — it knows
// nothing about files or inodes — and it works on batches so that a request
// touching several chunks costs one round trip.  This is the seam a distributed
// implementation plugs into:
//
//   * LocalStorageClient  — one local target, the single-node deployment;
//   * ChainStorageClient  — a chain of targets (head -> tail) selected by a
//                           placement policy, written through and read from the
//                           tail, which is the 3FS chain-replication model.
#pragma once

#include <cstdint>
#include <span>

#include "litefs/common/bytes.h"
#include "litefs/common/status.h"
#include "litefs/storage/chunk_id.h"
#include "litefs/storage/storage_target.h"

namespace litefs::storage {

struct ReadIo {
  ChunkId chunk;
  uint32_t offset{0};
  MutableByteSpan buffer;
  uint32_t bytes_read{0};
  Status status;
};

struct WriteIo {
  ChunkId chunk;
  uint32_t offset{0};
  ByteSpan data;
  Status status;
};

class StorageClient {
 public:
  virtual ~StorageClient() = default;

  // Executes every request; per-request failures are reported in `status`
  // rather than aborting the batch.
  virtual void batchRead(std::span<ReadIo> requests) = 0;
  virtual void batchWrite(std::span<WriteIo> requests) = 0;

  virtual Status removeChunks(std::span<const ChunkId> chunks) = 0;
  virtual Status truncateChunk(const ChunkId& chunk, uint32_t length) = 0;
  virtual Status syncChunks(std::span<const ChunkId> chunks) = 0;
  [[nodiscard]] virtual Result<ChunkInfo> queryChunk(const ChunkId& chunk) = 0;

  // Size of a chunk, which is also the alignment of the chunk index.
  [[nodiscard]] virtual uint32_t chunkSize() const = 0;
};

}  // namespace litefs::storage
