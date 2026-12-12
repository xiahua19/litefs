// Storage client for a single local target.
#pragma once

#include <memory>

#include "litefs/common/thread_pool.h"
#include "litefs/storage/storage_client.h"
#include "litefs/storage/storage_target.h"

namespace litefs::storage {

class LocalStorageClient final : public StorageClient {
 public:
  // `pool` may be null, in which case batches run inline.
  LocalStorageClient(std::shared_ptr<StorageTarget> target, std::shared_ptr<ThreadPool> pool);

  void batchRead(std::span<ReadIo> requests) override;
  void batchWrite(std::span<WriteIo> requests) override;
  Status removeChunks(std::span<const ChunkId> chunks) override;
  Status truncateChunk(const ChunkId& chunk, uint32_t length) override;
  Status syncChunks(std::span<const ChunkId> chunks) override;
  [[nodiscard]] Result<ChunkInfo> queryChunk(const ChunkId& chunk) override;
  [[nodiscard]] uint32_t chunkSize() const override;

 private:
  std::shared_ptr<StorageTarget> target_;
  std::shared_ptr<ThreadPool> pool_;
  uint32_t chunk_size_;
};

}  // namespace litefs::storage
