#include "litefs/fuse/fuse_mount.h"

#include <fcntl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "litefs/common/file_util.h"
#include "litefs/common/log.h"

namespace litefs::fuse {
namespace {

constexpr const char* kFuseDevice = "/dev/fuse";

Result<int> openFuseDevice() {
  const int fd = ::open(kFuseDevice, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return Status::ioError(errnoMessage((std::string("open ") + kFuseDevice).c_str()));
  }
  return fd;
}

std::string kernelOptions(int fd, const MountOptions& options) {
  std::string text;
  text.append("fd=").append(std::to_string(fd));
  text.append(",rootmode=40000");
  text.append(",user_id=").append(std::to_string(static_cast<unsigned long>(::getuid())));
  text.append(",group_id=").append(std::to_string(static_cast<unsigned long>(::getgid())));
  if (options.allow_other) {
    text.append(",allow_other");
  }
  if (options.default_permissions) {
    text.append(",default_permissions");
  }
  if (options.noatime) {
    text.append(",noatime");
  }
  text.append(",max_read=").append(std::to_string(options.max_read));
  return text;
}

std::string helperOptions(const MountOptions& options) {
  std::string text;
  text.append("fsname=").append(options.fsname);
  text.append(",subtype=").append(options.subtype);
  if (options.allow_other) {
    text.append(",allow_other");
  }
  if (options.default_permissions) {
    text.append(",default_permissions");
  }
  if (options.noatime) {
    text.append(",noatime");
  }
  return text;
}

Status mountDirect(int fd, const std::string& mountpoint, const MountOptions& options) {
  const std::string type = "fuse." + options.subtype;
  const std::string text = kernelOptions(fd, options);
  if (::mount(options.fsname.c_str(), mountpoint.c_str(), type.c_str(), MS_NOSUID | MS_NODEV,
              text.c_str()) != 0) {
    return Status::ioError(errnoMessage("mount"));
  }
  return Status::success();
}

// Replaces the current process with the fusermount helper.  `commfd` is the
// descriptor the helper passes the /dev/fuse file descriptor back on.
[[noreturn]] void execHelper(const std::vector<std::string>& argv, const char* commfd) {
  if (commfd != nullptr) {
    ::setenv("_FUSE_COMMFD", commfd, 1);  // NOLINT(concurrency-mt-unsafe) before any thread
  }
  for (const char* const program : {"fusermount3", "fusermount"}) {
    std::vector<char*> args;
    args.reserve(argv.size() + 2);
    args.push_back(const_cast<char*>(program));
    for (const std::string& arg : argv) {
      args.push_back(const_cast<char*>(arg.c_str()));
    }
    args.push_back(nullptr);
    ::execvp(program, args.data());
  }
  ::_exit(127);
}

// Runs the helper and returns its exit status, or -1 when it could not be run.
int runHelper(const std::vector<std::string>& argv) {
  const pid_t pid = ::fork();
  if (pid < 0) {
    return -1;
  }
  if (pid == 0) {
    execHelper(argv, nullptr);
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) < 0) {
    return -1;
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

Result<int> receiveDescriptor(int socket) {
  struct msghdr message {};
  char control[CMSG_SPACE(sizeof(int))] = {};
  char dummy = 0;
  struct iovec iov {};
  iov.iov_base = &dummy;
  iov.iov_len = sizeof(dummy);
  message.msg_iov = &iov;
  message.msg_iovlen = 1;
  message.msg_control = control;
  message.msg_controllen = sizeof(control);

  const ssize_t received = ::recvmsg(socket, &message, 0);
  if (received < 0) {
    return Status::ioError(errnoMessage("recvmsg from fusermount"));
  }
  const struct cmsghdr* header = CMSG_FIRSTHDR(&message);
  if (header == nullptr || header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
      header->cmsg_len < CMSG_LEN(sizeof(int))) {
    return Status::ioError("fusermount did not pass a descriptor");
  }
  int fd = -1;
  std::memcpy(&fd, CMSG_DATA(header), sizeof(fd));
  return fd;
}

Result<int> mountWithHelper(const std::string& mountpoint, const MountOptions& options) {
  int pair[2] = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
    return Status::ioError(errnoMessage("socketpair"));
  }

  const std::vector<std::string> argv = {"-o", helperOptions(options), "--", mountpoint};
  const std::string commfd = std::to_string(pair[1]);

  const pid_t pid = ::fork();
  if (pid < 0) {
    const Status status = Status::ioError(errnoMessage("fork"));
    ::close(pair[0]);
    ::close(pair[1]);
    return status;
  }
  if (pid == 0) {
    ::close(pair[0]);
    execHelper(argv, commfd.c_str());
  }

  ::close(pair[1]);
  auto descriptor = receiveDescriptor(pair[0]);
  ::close(pair[0]);

  int status = 0;
  ::waitpid(pid, &status, 0);
  if (!descriptor.ok()) {
    return Status::ioError("fusermount failed: " + descriptor.status().message());
  }
  if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
    ::close(descriptor.value());
    return Status::ioError("fusermount exited with status " + std::to_string(WEXITSTATUS(status)));
  }
  return descriptor.value();
}

}  // namespace

FuseMount::FuseMount(int fd, std::string mountpoint, bool mounted)
    : fd_(fd), mountpoint_(std::move(mountpoint)), mounted_(mounted) {}

FuseMount::~FuseMount() {
  static_cast<void>(unmount());
}

Result<std::unique_ptr<FuseMount>> FuseMount::mount(std::string_view mountpoint,
                                                    const MountOptions& options) {
  if (mountpoint.empty()) {
    return Status::invalidArgument("mount point is empty");
  }
  const std::string target(mountpoint);
  struct stat info {};
  if (::stat(target.c_str(), &info) != 0) {
    return Status::ioError(errnoMessage(("stat " + target).c_str()));
  }
  if (!S_ISDIR(info.st_mode)) {
    return Status::notDirectory("mount point " + target + " is not a directory");
  }

  auto device = openFuseDevice();
  if (!device.ok()) {
    return device.status();
  }

  const Status direct = mountDirect(device.value(), target, options);
  if (direct.ok()) {
    return std::unique_ptr<FuseMount>(new FuseMount(device.value(), target, /*mounted=*/true));
  }
  ::close(device.value());

  LITEFS_LOG(Info, "mount(2) failed (%s), falling back to fusermount", direct.message().c_str());
  auto descriptor = mountWithHelper(target, options);
  if (!descriptor.ok()) {
    return Status::ioError("cannot mount on " + target + ": " + direct.message() + "; " +
                           descriptor.status().message());
  }
  return std::unique_ptr<FuseMount>(new FuseMount(descriptor.value(), target, /*mounted=*/true));
}

Status FuseMount::unmount() {
  Status result = Status::success();
  if (mounted_) {
    mounted_ = false;
    if (::umount2(mountpoint_.c_str(), 0) != 0) {
      const std::vector<std::string> argv = {"-u", "-z", "--", mountpoint_};
      if (runHelper(argv) != 0) {
        result = Status::ioError(errnoMessage(("umount " + mountpoint_).c_str()));
      }
    }
  }
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  return result;
}

}  // namespace litefs::fuse
