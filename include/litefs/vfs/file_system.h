// The file system client: POSIX-shaped operations on top of the metadata
// service and the storage client.
//
// A file is a sequence of chunks addressed arithmetically from its offset, so
// a read or a write is turned into one batch of per-chunk requests and handed
// to the storage client as a unit.  The metadata layer only learns about a
// write when it changes the file length.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "litefs/common/status.h"
#include "litefs/common/striped_mutex.h"
#include "litefs/common/thread_pool.h"
#include "litefs/kv/mvcc_store.h"
#include "litefs/meta/local_metadata_service.h"
#include "litefs/meta/metadata_service.h"
#include "litefs/storage/chunk_id.h"
#include "litefs/storage/local_chunk_store.h"
#include "litefs/storage/storage_client.h"

namespace litefs::vfs {

struct FileSystemOptions {
  // Directory holding the metadata key/value store.
  std::string meta_directory;
  // Directory holding the chunk files.
  std::string data_directory;
  uint32_t chunk_size{1U << 20};
  uint32_t block_size{64U << 10};
  // fsync the metadata log before acknowledging a metadata operation.
  bool sync_metadata{true};
  size_t io_threads{8};
  size_t fd_cache_size{2048};
};

struct StatFs {
  uint64_t total_bytes{0};
  uint64_t free_bytes{0};
  uint64_t total_inodes{0};
  uint64_t free_inodes{0};
  uint32_t block_size{0};
};

class FileSystem {
 public:
  using Handle = uint64_t;

  // Opens (and formats, if necessary) a file system rooted at the configured
  // directories, then reclaims inodes that were orphaned by a crash.
  [[nodiscard]] static Result<std::unique_ptr<FileSystem>> open(FileSystemOptions options);

  ~FileSystem();

  FileSystem(const FileSystem&) = delete;
  FileSystem& operator=(const FileSystem&) = delete;

  [[nodiscard]] Result<meta::Inode> getattr(meta::InodeId id);
  Status setattr(meta::InodeId id, const meta::SetAttr& attributes);
  [[nodiscard]] Result<meta::InodeId> lookup(meta::InodeId parent, std::string_view name);

  // Creates a regular file and, when `handle` is not null, opens it.
  [[nodiscard]] Result<meta::Inode> create(meta::InodeId parent, std::string_view name,
                                           uint32_t mode, uint32_t uid, uint32_t gid,
                                           Handle* handle);
  [[nodiscard]] Result<meta::Inode> mkdir(meta::InodeId parent, std::string_view name,
                                          uint32_t mode, uint32_t uid, uint32_t gid);
  [[nodiscard]] Result<meta::Inode> symlink(meta::InodeId parent, std::string_view name,
                                            std::string_view target, uint32_t uid, uint32_t gid);
  [[nodiscard]] Result<meta::Inode> link(meta::InodeId target, meta::InodeId new_parent,
                                         std::string_view new_name);

  Status unlink(meta::InodeId parent, std::string_view name);
  Status rmdir(meta::InodeId parent, std::string_view name);
  Status rename(meta::InodeId old_parent, std::string_view old_name, meta::InodeId new_parent,
                std::string_view new_name, uint32_t flags);
  [[nodiscard]] Result<std::string> readlink(meta::InodeId id);

  [[nodiscard]] Result<Handle> open(meta::InodeId id, int flags);
  [[nodiscard]] Result<size_t> read(Handle handle, void* buffer, size_t size, uint64_t offset);
  [[nodiscard]] Result<size_t> write(Handle handle, const void* buffer, size_t size,
                                     uint64_t offset);
  Status fsync(Handle handle);
  Status release(Handle handle);

  [[nodiscard]] Result<std::vector<meta::DirEntry>> readdir(meta::InodeId directory,
                                                            std::string_view cursor, size_t limit);
  [[nodiscard]] Result<StatFs> statfs() const;

  // Makes all metadata durable.
  Status sync();

  // Maintenance: verifies every chunk checksum and drops chunks that no
  // longer belong to a live inode.
  Status verifyChunks();
  Status collectGarbage();

  [[nodiscard]] uint32_t chunkSize() const noexcept { return options_.chunk_size; }
  [[nodiscard]] meta::MetadataService& metadata() noexcept { return *metadata_; }
  [[nodiscard]] storage::StorageClient& storage() noexcept { return *storage_client_; }
  [[nodiscard]] storage::LocalChunkStore& chunkStore() noexcept { return *chunk_store_; }
  [[nodiscard]] kv::MvccStore& store() noexcept { return *store_; }
  [[nodiscard]] static storage::ChunkId chunkIdFor(meta::InodeId inode, uint64_t offset,
                                                   uint32_t chunk_size) noexcept;

 private:
  struct OpenFile {
    meta::InodeId ino{meta::kInvalidInodeId};
    int flags{0};
    std::mutex dirty_mutex;
    std::unordered_set<storage::ChunkId, storage::ChunkIdHash> dirty_chunks;
  };

  explicit FileSystem(FileSystemOptions options);

  [[nodiscard]] std::shared_ptr<OpenFile> findHandle(Handle handle);
  [[nodiscard]] Result<Handle> registerHandle(meta::InodeId id, int flags);
  [[nodiscard]] Result<uint64_t> fileSize(meta::InodeId id);
  void forgetSize(meta::InodeId id);
  void maybeReap(meta::InodeId id);
  Status reapInode(meta::InodeId id);
  Status trimChunks(meta::InodeId id, uint64_t old_size, uint64_t new_size);

  FileSystemOptions options_;
  std::unique_ptr<kv::MvccStore> store_;
  std::unique_ptr<meta::LocalMetadataService> metadata_;
  std::shared_ptr<storage::LocalChunkStore> chunk_store_;
  std::unique_ptr<storage::StorageClient> storage_client_;
  std::shared_ptr<ThreadPool> io_pool_;

  StripedMutex<1024> inode_locks_;

  std::mutex handles_mutex_;
  std::unordered_map<Handle, std::shared_ptr<OpenFile>> handles_;
  std::unordered_map<meta::InodeId, uint32_t> open_counts_;
  std::atomic<Handle> next_handle_{1};

  std::mutex sizes_mutex_;
  std::unordered_map<meta::InodeId, uint64_t> size_cache_;
};

}  // namespace litefs::vfs
