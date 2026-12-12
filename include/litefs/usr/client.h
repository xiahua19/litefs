// In-process userspace client: the "userspace FUSE" path.
//
// An application that links against litefs can drive the same file system the
// daemon serves, without a kernel mount and without a context switch per
// operation.  Reads and writes may be submitted as a batch that runs in
// parallel, which is the userspace counterpart of the io_uring-style USRBIO
// interface in 3FS: the batch is the unit of work, and one submission can
// touch many files and many chunks.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "litefs/common/status.h"
#include "litefs/common/thread_pool.h"
#include "litefs/meta/inode.h"
#include "litefs/vfs/file_system.h"

namespace litefs::usr {

struct IoRequest {
  vfs::FileSystem::Handle handle{0};
  uint64_t offset{0};
  void* buffer{nullptr};
  size_t size{0};
  bool write{false};
  size_t transferred{0};
  Status status;
};

class IoBatch {
 public:
  void addRead(vfs::FileSystem::Handle handle, void* buffer, size_t size, uint64_t offset);
  void addWrite(vfs::FileSystem::Handle handle, const void* buffer, size_t size, uint64_t offset);

  [[nodiscard]] std::span<IoRequest> requests() noexcept { return requests_; }
  [[nodiscard]] size_t size() const noexcept { return requests_.size(); }
  void clear() noexcept { requests_.clear(); }

 private:
  friend class Client;
  std::vector<IoRequest> requests_;
};

class Client {
 public:
  // `io_threads` bounds the parallelism of submit().
  explicit Client(vfs::FileSystem& file_system, size_t io_threads = 8);

  // Namespace operations.  Paths are absolute, or relative to the root.
  [[nodiscard]] Result<meta::Inode> stat(std::string_view path);
  [[nodiscard]] Result<meta::Inode> lstat(std::string_view path);
  [[nodiscard]] Result<meta::Inode> create(std::string_view path, uint32_t mode,
                                           vfs::FileSystem::Handle* handle = nullptr);
  [[nodiscard]] Result<meta::Inode> mkdir(std::string_view path, uint32_t mode);
  [[nodiscard]] Result<meta::Inode> symlink(std::string_view target, std::string_view path);
  [[nodiscard]] Result<meta::Inode> link(std::string_view target, std::string_view path);
  [[nodiscard]] Result<std::string> readlink(std::string_view path);
  Status unlink(std::string_view path);
  Status rmdir(std::string_view path);
  Status rename(std::string_view from, std::string_view to, uint32_t flags = 0);
  Status setattr(std::string_view path, const meta::SetAttr& attributes);
  [[nodiscard]] Result<std::vector<meta::DirEntry>> readdir(std::string_view path);

  // File operations.
  [[nodiscard]] Result<vfs::FileSystem::Handle> open(std::string_view path, int flags);
  [[nodiscard]] Result<size_t> read(vfs::FileSystem::Handle handle, void* buffer, size_t size,
                                    uint64_t offset);
  [[nodiscard]] Result<size_t> write(vfs::FileSystem::Handle handle, const void* buffer,
                                     size_t size, uint64_t offset);
  Status fsync(vfs::FileSystem::Handle handle);
  Status close(vfs::FileSystem::Handle handle);

  // Executes every request of the batch, in parallel where possible, and
  // records the outcome in each request.
  void submit(IoBatch& batch);

 private:
  [[nodiscard]] Result<meta::InodeId> resolve(std::string_view path, bool follow_last);
  [[nodiscard]] Result<meta::InodeId> parentOf(std::string_view path, std::string* name);
  void execute(IoRequest& request);

  vfs::FileSystem& file_system_;
  std::unique_ptr<ThreadPool> pool_;
};

}  // namespace litefs::usr
