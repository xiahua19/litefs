// Mounting and unmounting a FUSE file system without libfuse.
//
// Two paths are supported: a direct mount(2), which needs CAP_SYS_ADMIN, and
// the fusermount3 helper, which hands the /dev/fuse descriptor back over a
// unix socket.  Both yield a descriptor that preserves message boundaries,
// which is all the protocol server in ufuse_server.h needs.
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "litefs/common/status.h"

namespace litefs::fuse {

struct MountOptions {
  bool allow_other{false};
  bool default_permissions{false};
  bool noatime{false};
  // Value advertised to the kernel; must not exceed the server's max_read.
  size_t max_read{1U << 20};
  std::string fsname{"litefs"};
  std::string subtype{"litefs"};
};

class FuseMount {
 public:
  // Mounts a FUSE file system on `mountpoint` and returns the open device.
  [[nodiscard]] static Result<std::unique_ptr<FuseMount>> mount(std::string_view mountpoint,
                                                                const MountOptions& options);

  ~FuseMount();

  FuseMount(const FuseMount&) = delete;
  FuseMount& operator=(const FuseMount&) = delete;

  [[nodiscard]] int fd() const noexcept { return fd_; }
  [[nodiscard]] const std::string& mountpoint() const noexcept { return mountpoint_; }

  // Unmounts and closes the device.  Called by the destructor as well.
  Status unmount();

 private:
  FuseMount(int fd, std::string mountpoint, bool mounted);

  int fd_;
  std::string mountpoint_;
  bool mounted_;
};

}  // namespace litefs::fuse
