// The libfuse3 low-level front-end: the "standard FUSE" path.
//
// The adapter is a thin translation layer between libfuse's callbacks and the
// file system operations; all state lives in vfs::FileSystem, so the same
// instance can be served through either front-end.
#pragma once

#include <memory>
#include <string>

#include "litefs/common/status.h"
#include "litefs/vfs/file_system.h"

namespace litefs::fuse {

struct LibfuseOptions {
  std::string mountpoint;
  bool allow_other{false};
  bool default_permissions{false};
  bool debug{false};
  bool readdir_plus{true};
  bool direct_io{false};
  size_t worker_threads{8};
  size_t max_write{1U << 20};
  size_t max_read{1U << 20};
  size_t max_readahead{1U << 20};
  unsigned int max_background{32};
  // Kernel attribute and directory entry cache timeouts, in seconds.
  double entry_timeout{1.0};
  double attr_timeout{1.0};
};

class LibfuseServer {
 public:
  LibfuseServer(vfs::FileSystem& file_system, LibfuseOptions options);
  ~LibfuseServer();

  LibfuseServer(const LibfuseServer&) = delete;
  LibfuseServer& operator=(const LibfuseServer&) = delete;

  // Mounts and serves until the file system is unmounted, a signal arrives or
  // requestStop() is called.
  Status serve();

  // Asks serve() to return; safe to call from another thread.
  void requestStop();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace litefs::fuse
