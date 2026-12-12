// Storage client that spreads chunks over a chain of targets.
//
// Writes go head -> tail in order, so the tail always holds the newest
// committed version; reads are served by the tail-most reachable target.
// This is the shape of 3FS chain replication (CRAQ) with the network replaced
// by the StorageTarget interface: replacing LocalChunkStore with an RPC target
// is what turns this into a distributed client.
#pragma once

#include <memory>
#include <unordered_map>
#include <vector>

#include "litefs/common/thread_pool.h"
#include "litefs/storage/placement.h"
#include "litefs/storage/storage_client.h"
#include "litefs/storage/storage_target.h"

namespace litefs::storage {

class ChainStorageClient final : public StorageClient {
 public:
  ChainStorageClient(std::vector<std::shared_ptr<StorageTarget>> targets,
                     std::shared_ptr<PlacementPolicy> placement, size_t chain_width,
                     uint32_t chunk_size, std::shared_ptr<ThreadPool> pool);

  void batchRead(std::span<ReadIo> requests) override;
  void batchWrite(std::span<WriteIo> requests) override;
  Status removeChunks(std::span<const ChunkId> chunks) override;
  Status truncateChunk(const ChunkId& chunk, uint32_t length) override;
  Status syncChunks(std::span<const ChunkId> chunks) override;
  [[nodiscard]] Result<ChunkInfo> queryChunk(const ChunkId& chunk) override;
  [[nodiscard]] uint32_t chunkSize() const override { return chunk_size_; }

 private:
  [[nodiscard]] std::shared_ptr<StorageTarget> findTarget(TargetId id) const;
  [[nodiscard]] Result<std::vector<std::shared_ptr<StorageTarget>>> chainFor(
      const ChunkId& chunk) const;

  std::unordered_map<TargetId, std::shared_ptr<StorageTarget>> targets_;
  std::shared_ptr<PlacementPolicy> placement_;
  size_t chain_width_;
  uint32_t chunk_size_;
  std::shared_ptr<ThreadPool> pool_;
};

}  // namespace litefs::storage
