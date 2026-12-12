// Local chunk store: one storage target backed by a directory of chunk files.
//
// On-disk layout of a chunk file:
//
//   header (32 bytes)  magic | version | capacity | length | header crc | pad
//   block 0            block_size bytes of data | crc32c of the block (4 bytes)
//   block 1            ...
//
// Every block is self-describing, so a write is a single contiguous
// pwritev() of [data | checksum] and a read verifies the block it touches
// without consulting any other metadata.  A block that was never written is
// either absent from the file or still an unwritten sparse region, and reads
// back as zeroes, which is how holes inside a chunk are represented;
// truncating a chunk cuts the file back to the end of the last retained block,
// so the space is genuinely released.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "litefs/common/striped_mutex.h"
#include "litefs/storage/storage_target.h"

namespace litefs::storage {

struct LocalChunkStoreOptions {
  std::string directory;
  // Must be a multiple of block_size; the default matches the 3FS "small
  // chunk" tier rounded to a convenient size for a single node.
  uint32_t chunk_size{1U << 20};
  uint32_t block_size{64U << 10};
  // Maximum number of chunk files kept open.
  size_t fd_cache_size{2048};
};

class LocalChunkStore final : public StorageTarget {
 public:
  LocalChunkStore(TargetId id, LocalChunkStoreOptions options);
  ~LocalChunkStore() override;

  LocalChunkStore(const LocalChunkStore&) = delete;
  LocalChunkStore& operator=(const LocalChunkStore&) = delete;

  // Creates the directory hierarchy.  Must be called before any other method.
  Status open();

  [[nodiscard]] TargetId id() const override { return id_; }
  [[nodiscard]] uint32_t chunkCapacity() const override { return options_.chunk_size; }
  [[nodiscard]] Result<ChunkInfo> queryChunk(const ChunkId& chunk) override;
  Status writeChunk(const ChunkId& chunk, uint32_t offset, ByteSpan data,
                    const WriteOptions& options) override;
  [[nodiscard]] Result<uint32_t> readChunk(const ChunkId& chunk, uint32_t offset,
                                           MutableByteSpan out,
                                           const ReadOptions& options) override;
  Status truncateChunk(const ChunkId& chunk, uint32_t length) override;
  Status removeChunk(const ChunkId& chunk) override;
  Status syncChunk(const ChunkId& chunk) override;

  // Enumerates every chunk held by this target (fsck and garbage collection).
  [[nodiscard]] Result<std::vector<ChunkId>> listChunks() const;
  // Re-reads every block of a chunk and verifies its checksum.
  Status verifyChunk(const ChunkId& chunk);

 private:
  class FileCache;

  [[nodiscard]] std::string chunkPath(const ChunkId& chunk) const;
  [[nodiscard]] Result<int> openChunkFile(const ChunkId& chunk, bool create);
  [[nodiscard]] static Status readHeader(int fd, ChunkInfo* info);
  [[nodiscard]] static Status writeHeader(int fd, const ChunkInfo& info);

  TargetId id_;
  LocalChunkStoreOptions options_;
  std::unique_ptr<FileCache> cache_;
  StripedSharedMutex<256> chunk_locks_;
  bool open_{false};
};

}  // namespace litefs::storage
