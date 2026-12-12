// A userspace implementation of the FUSE kernel protocol.
//
// The server speaks the /dev/fuse wire protocol directly (the structures come
// from <linux/fuse.h>), so it needs neither libfuse nor any other dependency.
// Because it only requires a descriptor that preserves message boundaries, it
// can also be driven over a socketpair, which is how the protocol layer is
// tested without a kernel mount.
//
// Requests are read by one thread and dispatched to a pool of workers;
// replies carry the request's `unique` id, so they may be written out of
// order.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "litefs/common/status.h"
#include "litefs/vfs/file_system.h"

namespace litefs::fuse {

struct UfuseOptions {
  size_t worker_threads{8};
  size_t max_write{1U << 20};
  size_t max_read{1U << 20};
  size_t max_readahead{1U << 20};
  // Kernel attribute and directory entry cache timeouts, in seconds.
  double entry_timeout{1.0};
  double attr_timeout{1.0};
  bool readdir_plus{true};
  bool direct_io{false};
  uint16_t max_background{32};
};

class UfuseServer {
 public:
  UfuseServer(vfs::FileSystem& file_system, UfuseOptions options);
  ~UfuseServer();

  UfuseServer(const UfuseServer&) = delete;
  UfuseServer& operator=(const UfuseServer&) = delete;

  // Serves requests read from `fd` until the device is closed or unmounted, a
  // FUSE_DESTROY arrives, or stop() is called.  `fd` is typically /dev/fuse.
  Status serve(int fd);

  // Asks serve() to return; safe to call from another thread.
  void requestStop();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace litefs::fuse
