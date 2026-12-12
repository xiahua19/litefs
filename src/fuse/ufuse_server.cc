#include "litefs/fuse/ufuse_server.h"

#include <fcntl.h>
#include <linux/fuse.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "litefs/common/file_util.h"
#include "litefs/common/log.h"

namespace litefs::fuse {
namespace {

constexpr size_t kRequestHeaderSize = sizeof(struct fuse_in_header);
constexpr size_t kMaxQueueDepth = 2048;

struct Request {
  uint64_t unique{0};
  uint32_t opcode{0};
  uint64_t nodeid{0};
  uint32_t uid{0};
  uint32_t gid{0};
  std::vector<uint8_t> payload;
};

struct DirHandle {
  std::vector<meta::DirEntry> entries;
};

uint32_t typeToMode(meta::FileType type) noexcept {
  switch (type) {
    case meta::FileType::kRegular:
      return S_IFREG;
    case meta::FileType::kDirectory:
      return S_IFDIR;
    case meta::FileType::kSymlink:
      return S_IFLNK;
    case meta::FileType::kCharDevice:
      return S_IFCHR;
    case meta::FileType::kBlockDevice:
      return S_IFBLK;
    case meta::FileType::kFifo:
      return S_IFIFO;
    case meta::FileType::kSocket:
      return S_IFSOCK;
  }
  return S_IFREG;
}

void splitTimeout(double seconds, uint64_t* whole, uint32_t* nanoseconds) noexcept {
  const double clamped = std::max(0.0, seconds);
  *whole = static_cast<uint64_t>(clamped);
  *nanoseconds = static_cast<uint32_t>((clamped - static_cast<double>(*whole)) * 1e9);
}

void fillAttr(struct fuse_attr* attr, const meta::Inode& inode) noexcept {
  std::memset(attr, 0, sizeof(*attr));
  attr->ino = inode.id;
  attr->size = inode.size;
  attr->blocks = (inode.size + 511) / 512;
  attr->atime = static_cast<uint64_t>(inode.atime_ns / 1'000'000'000);
  attr->mtime = static_cast<uint64_t>(inode.mtime_ns / 1'000'000'000);
  attr->ctime = static_cast<uint64_t>(inode.ctime_ns / 1'000'000'000);
  attr->atimensec = static_cast<uint32_t>(inode.atime_ns % 1'000'000'000);
  attr->mtimensec = static_cast<uint32_t>(inode.mtime_ns % 1'000'000'000);
  attr->ctimensec = static_cast<uint32_t>(inode.ctime_ns % 1'000'000'000);
  attr->mode = typeToMode(inode.type) | (inode.mode & 07777U);
  attr->nlink = inode.nlink;
  attr->uid = inode.uid;
  attr->gid = inode.gid;
  attr->rdev = inode.rdev;
  attr->blksize = 4096;
}

std::string_view nameAt(const Request& request, size_t offset) noexcept {
  if (offset >= request.payload.size()) {
    return {};
  }
  const auto* base = reinterpret_cast<const char*>(request.payload.data() + offset);
  const size_t available = request.payload.size() - offset;
  return {base, ::strnlen(base, available)};
}

template<typename T>
bool readStruct(const Request& request, size_t offset, T* out) noexcept {
  if (request.payload.size() < offset + sizeof(T)) {
    return false;
  }
  std::memcpy(out, request.payload.data() + offset, sizeof(T));
  return true;
}

Status writevAll(int fd, struct iovec* iov, int count) {
  int first = 0;
  while (first < count) {
    const ssize_t written = ::writev(fd, iov + first, count - first);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::ioError(errnoMessage("writev to the fuse device"));
    }
    if (written == 0) {
      return Status::ioError("writev to the fuse device wrote no bytes");
    }
    auto remaining = static_cast<size_t>(written);
    while (first < count && remaining >= iov[first].iov_len) {
      remaining -= iov[first].iov_len;
      ++first;
    }
    if (first < count && remaining > 0) {
      iov[first].iov_base = static_cast<uint8_t*>(iov[first].iov_base) + remaining;
      iov[first].iov_len -= remaining;
    }
  }
  return Status::success();
}

}  // namespace

struct UfuseServer::Impl {
  vfs::FileSystem& file_system;
  UfuseOptions options;
  int fd{-1};
  int stop_fd{-1};
  std::atomic<bool> stopping{false};

  std::mutex queue_mutex;
  std::condition_variable queue_cv;
  std::condition_variable space_cv;
  std::deque<Request> queue;
  bool draining{false};

  std::mutex reply_mutex;
  std::mutex dir_mutex;
  std::unordered_map<uint64_t, std::shared_ptr<DirHandle>> dir_handles;
  std::atomic<uint64_t> next_dir_handle{1};

  std::vector<std::thread> workers;

  Impl(vfs::FileSystem& fs, UfuseOptions opts) : file_system(fs), options(opts) {}

  ~Impl() {
    if (stop_fd >= 0) {
      ::close(stop_fd);
    }
  }

  // -- request plumbing ----------------------------------------------------

  Status readLoop() {
    std::vector<uint8_t> buffer(options.max_write + 4096 + kRequestHeaderSize);
    while (!stopping.load(std::memory_order_acquire)) {
      struct pollfd fds[2] = {};
      fds[0].fd = fd;
      fds[0].events = POLLIN;
      fds[1].fd = stop_fd;
      fds[1].events = POLLIN;

      const int ready = ::poll(fds, 2, -1);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return Status::ioError(errnoMessage("poll on the fuse device"));
      }
      if ((fds[1].revents & POLLIN) != 0) {
        return Status::success();  // stop() was called
      }
      if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
        continue;
      }

      const ssize_t size = ::read(fd, buffer.data(), buffer.size());
      if (size < 0) {
        if (errno == EINTR || errno == EAGAIN) {
          continue;
        }
        if (errno == ENODEV || errno == ENOTCONN) {
          return Status::success();  // unmounted
        }
        return Status::ioError(errnoMessage("read from the fuse device"));
      }
      if (size == 0) {
        return Status::success();  // the peer went away
      }
      if (static_cast<size_t>(size) < kRequestHeaderSize) {
        return Status::corruption("short fuse request");
      }

      struct fuse_in_header header {};
      std::memcpy(&header, buffer.data(), sizeof(header));
      const size_t extension_bytes = static_cast<size_t>(header.total_extlen) * 8;
      if (header.len < kRequestHeaderSize + extension_bytes ||
          header.len > static_cast<size_t>(size)) {
        return Status::corruption("malformed fuse request length");
      }

      Request request;
      request.unique = header.unique;
      request.opcode = header.opcode;
      request.nodeid = header.nodeid;
      request.uid = header.uid;
      request.gid = header.gid;
      const size_t payload_size = header.len - kRequestHeaderSize - extension_bytes;
      request.payload.assign(buffer.begin() + static_cast<long>(kRequestHeaderSize),
                             buffer.begin() + static_cast<long>(kRequestHeaderSize + payload_size));

      std::unique_lock<std::mutex> lock(queue_mutex);
      space_cv.wait(lock, [this] { return queue.size() < kMaxQueueDepth; });
      queue.push_back(std::move(request));
      lock.unlock();
      queue_cv.notify_one();
    }
    return Status::success();
  }

  void workerLoop() {
    while (true) {
      Request request;
      {
        std::unique_lock<std::mutex> lock(queue_mutex);
        queue_cv.wait(lock, [this] { return !queue.empty() || draining; });
        if (queue.empty()) {
          return;
        }
        request = std::move(queue.front());
        queue.pop_front();
      }
      space_cv.notify_one();
      handle(request);
    }
  }

  void reply(uint64_t unique, int error, const void* data, size_t size) {
    struct fuse_out_header header {};
    header.unique = unique;
    header.error = error;
    header.len = static_cast<uint32_t>(sizeof(header) + (error == 0 ? size : 0));

    struct iovec iov[2];
    iov[0].iov_base = &header;
    iov[0].iov_len = sizeof(header);
    iov[1].iov_base = const_cast<void*>(data);
    iov[1].iov_len = size;
    const int count = (error == 0 && size > 0) ? 2 : 1;

    std::lock_guard<std::mutex> guard(reply_mutex);
    const Status status = writevAll(fd, iov, count);
    if (!status.ok()) {
      LITEFS_LOG(Debug, "failed to send a reply: %s", status.toString().c_str());
    }
  }

  void replyStatus(uint64_t unique, const Status& status) {
    reply(unique, status.ok() ? 0 : status.toErrno(), nullptr, 0);
  }

  void replyError(uint64_t unique, int error) { reply(unique, error, nullptr, 0); }

  void replyEntry(uint64_t unique, const meta::Inode& inode) {
    struct fuse_entry_out out {};
    out.nodeid = inode.id;
    out.generation = 1;
    splitTimeout(options.entry_timeout, &out.entry_valid, &out.entry_valid_nsec);
    splitTimeout(options.attr_timeout, &out.attr_valid, &out.attr_valid_nsec);
    fillAttr(&out.attr, inode);
    reply(unique, 0, &out, sizeof(out));
  }

  void replyAttr(uint64_t unique, const meta::Inode& inode) {
    struct fuse_attr_out out {};
    splitTimeout(options.attr_timeout, &out.attr_valid, &out.attr_valid_nsec);
    fillAttr(&out.attr, inode);
    reply(unique, 0, &out, sizeof(out));
  }

  // -- directory handles ---------------------------------------------------

  Result<std::shared_ptr<DirHandle>> openDirectory(uint64_t nodeid) {
    auto inode = file_system.getattr(nodeid);
    if (!inode.ok()) {
      return inode.status();
    }
    if (!inode.value().isDirectory()) {
      return Status::notDirectory("inode is not a directory");
    }

    auto handle = std::make_shared<DirHandle>();
    handle->entries.push_back(meta::DirEntry{".", nodeid, meta::FileType::kDirectory});
    handle->entries.push_back(
        meta::DirEntry{"..", inode.value().parent, meta::FileType::kDirectory});

    std::string cursor;
    while (true) {
      auto page = file_system.readdir(nodeid, cursor, 1024);
      if (!page.ok()) {
        return page.status();
      }
      if (page.value().empty()) {
        break;
      }
      for (auto& entry : page.value()) {
        cursor = entry.name;
        handle->entries.push_back(std::move(entry));
      }
      if (page.value().size() < 1024) {
        break;
      }
    }
    return handle;
  }

  std::shared_ptr<DirHandle> findDirectory(uint64_t handle) {
    std::lock_guard<std::mutex> guard(dir_mutex);
    const auto it = dir_handles.find(handle);
    return it == dir_handles.end() ? nullptr : it->second;
  }

  // -- request handling ----------------------------------------------------

  void handle(const Request& request) {
    switch (request.opcode) {
      case FUSE_INIT:
        return handleInit(request);
      case FUSE_LOOKUP:
        return handleLookup(request);
      case FUSE_FORGET:
      case FUSE_BATCH_FORGET:
      case FUSE_INTERRUPT:
      case FUSE_NOTIFY_REPLY:
        return;  // no reply
      case FUSE_GETATTR:
        return handleGetattr(request);
      case FUSE_SETATTR:
        return handleSetattr(request);
      case FUSE_READLINK:
        return handleReadlink(request);
      case FUSE_SYMLINK:
        return handleSymlink(request);
      case FUSE_MKNOD:
        return handleMknod(request);
      case FUSE_MKDIR:
        return handleMkdir(request);
      case FUSE_UNLINK:
        return handleUnlink(request, /*directory=*/false);
      case FUSE_RMDIR:
        return handleUnlink(request, /*directory=*/true);
      case FUSE_RENAME:
        return handleRename(request, /*flags=*/0);
      case FUSE_RENAME2:
        return handleRename2(request);
      case FUSE_LINK:
        return handleLink(request);
      case FUSE_OPEN:
        return handleOpen(request);
      case FUSE_READ:
        return handleRead(request);
      case FUSE_WRITE:
        return handleWrite(request);
      case FUSE_STATFS:
        return handleStatfs(request);
      case FUSE_RELEASE:
        return handleRelease(request);
      case FUSE_FSYNC:
        return handleFsync(request);
      case FUSE_FLUSH:
      case FUSE_FSYNCDIR:
        return reply(request.unique, 0, nullptr, 0);
      case FUSE_OPENDIR:
        return handleOpendir(request);
      case FUSE_READDIR:
        return handleReaddir(request, /*plus=*/false);
      case FUSE_READDIRPLUS:
        return handleReaddir(request, /*plus=*/true);
      case FUSE_RELEASEDIR:
        return handleReleasedir(request);
      case FUSE_ACCESS:
        return reply(request.unique, 0, nullptr, 0);
      case FUSE_CREATE:
        return handleCreate(request);
      case FUSE_DESTROY:
        stopping.store(true, std::memory_order_release);
        return reply(request.unique, 0, nullptr, 0);
      default:
        return replyError(request.unique, -ENOSYS);
    }
  }

  void handleInit(const Request& request) {
    struct fuse_init_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    if (in.major != FUSE_KERNEL_VERSION) {
      return replyError(request.unique, -EPROTO);
    }

    uint32_t wanted = FUSE_ASYNC_READ | FUSE_ATOMIC_O_TRUNC | FUSE_BIG_WRITES | FUSE_MAX_PAGES |
                      FUSE_PARALLEL_DIROPS | FUSE_AUTO_INVAL_DATA;
    if (options.readdir_plus) {
      wanted |= FUSE_DO_READDIRPLUS | FUSE_READDIRPLUS_AUTO;
    }

    struct fuse_init_out out {};
    out.major = FUSE_KERNEL_VERSION;
    out.minor = std::min<uint32_t>(in.minor, FUSE_KERNEL_MINOR_VERSION);
    out.max_readahead = static_cast<uint32_t>(options.max_readahead);
    out.flags = in.flags & wanted;
    out.max_background = options.max_background;
    out.congestion_threshold = static_cast<uint16_t>(options.max_background * 3 / 4);
    out.max_write = static_cast<uint32_t>(options.max_write);
    out.time_gran = 1;
    out.max_pages = static_cast<uint16_t>(options.max_write / 4096);
    out.map_alignment = 0;
    reply(request.unique, 0, &out, sizeof(out));
  }

  void handleLookup(const Request& request) {
    const std::string_view name = nameAt(request, 0);
    auto ino = file_system.lookup(request.nodeid, name);
    if (!ino.ok()) {
      return replyStatus(request.unique, ino.status());
    }
    auto inode = file_system.getattr(ino.value());
    if (!inode.ok()) {
      return replyStatus(request.unique, inode.status());
    }
    replyEntry(request.unique, inode.value());
  }

  void handleGetattr(const Request& request) {
    auto inode = file_system.getattr(request.nodeid);
    if (!inode.ok()) {
      return replyStatus(request.unique, inode.status());
    }
    replyAttr(request.unique, inode.value());
  }

  void handleSetattr(const Request& request) {
    struct fuse_setattr_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }

    meta::SetAttr attributes;
    if ((in.valid & FATTR_MODE) != 0) {
      attributes.mode = in.mode & 07777U;
    }
    if ((in.valid & FATTR_UID) != 0) {
      attributes.uid = in.uid;
    }
    if ((in.valid & FATTR_GID) != 0) {
      attributes.gid = in.gid;
    }
    if ((in.valid & FATTR_SIZE) != 0) {
      attributes.size = in.size;
    }
    if ((in.valid & FATTR_ATIME) != 0) {
      attributes.atime_ns = static_cast<int64_t>(in.atime) * 1'000'000'000 + in.atimensec;
    } else if ((in.valid & FATTR_ATIME_NOW) != 0) {
      attributes.atime_ns = meta::currentTimeNanos();
    }
    if ((in.valid & FATTR_MTIME) != 0) {
      attributes.mtime_ns = static_cast<int64_t>(in.mtime) * 1'000'000'000 + in.mtimensec;
    } else if ((in.valid & FATTR_MTIME_NOW) != 0) {
      attributes.mtime_ns = meta::currentTimeNanos();
    }

    const Status status = file_system.setattr(request.nodeid, attributes);
    if (!status.ok()) {
      return replyStatus(request.unique, status);
    }
    auto inode = file_system.getattr(request.nodeid);
    if (!inode.ok()) {
      return replyStatus(request.unique, inode.status());
    }
    replyAttr(request.unique, inode.value());
  }

  void handleReadlink(const Request& request) {
    auto target = file_system.readlink(request.nodeid);
    if (!target.ok()) {
      return replyStatus(request.unique, target.status());
    }
    reply(request.unique, 0, target.value().data(), target.value().size());
  }

  void handleSymlink(const Request& request) {
    const std::string_view name = nameAt(request, 0);
    const std::string_view target = nameAt(request, name.size() + 1);
    auto inode = file_system.symlink(request.nodeid, name, target, request.uid, request.gid);
    if (!inode.ok()) {
      return replyStatus(request.unique, inode.status());
    }
    replyEntry(request.unique, inode.value());
  }

  void handleMknod(const Request& request) {
    struct fuse_mknod_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    const std::string_view name = nameAt(request, sizeof(in));
    if ((in.mode & S_IFMT) != S_IFREG && (in.mode & S_IFMT) != 0) {
      return replyError(request.unique, -ENOSYS);  // device nodes are not supported
    }
    auto inode =
        file_system.create(request.nodeid, name, in.mode, request.uid, request.gid, nullptr);
    if (!inode.ok()) {
      return replyStatus(request.unique, inode.status());
    }
    replyEntry(request.unique, inode.value());
  }

  void handleMkdir(const Request& request) {
    struct fuse_mkdir_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    const std::string_view name = nameAt(request, sizeof(in));
    auto inode = file_system.mkdir(request.nodeid, name, in.mode, request.uid, request.gid);
    if (!inode.ok()) {
      return replyStatus(request.unique, inode.status());
    }
    replyEntry(request.unique, inode.value());
  }

  void handleUnlink(const Request& request, bool directory) {
    const std::string_view name = nameAt(request, 0);
    const Status status = directory ? file_system.rmdir(request.nodeid, name)
                                    : file_system.unlink(request.nodeid, name);
    replyStatus(request.unique, status);
  }

  void handleRename(const Request& request, uint32_t flags) {
    struct fuse_rename_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    const std::string_view old_name = nameAt(request, sizeof(in));
    const std::string_view new_name = nameAt(request, sizeof(in) + old_name.size() + 1);
    const Status status = file_system.rename(request.nodeid, old_name, in.newdir, new_name, flags);
    replyStatus(request.unique, status);
  }

  void handleRename2(const Request& request) {
    struct fuse_rename2_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    const std::string_view old_name = nameAt(request, sizeof(in));
    const std::string_view new_name = nameAt(request, sizeof(in) + old_name.size() + 1);
    const Status status =
        file_system.rename(request.nodeid, old_name, in.newdir, new_name, in.flags);
    replyStatus(request.unique, status);
  }

  void handleLink(const Request& request) {
    struct fuse_link_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    const std::string_view new_name = nameAt(request, sizeof(in));
    auto inode = file_system.link(in.oldnodeid, request.nodeid, new_name);
    if (!inode.ok()) {
      return replyStatus(request.unique, inode.status());
    }
    replyEntry(request.unique, inode.value());
  }

  void handleOpen(const Request& request) {
    struct fuse_open_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    auto handle = file_system.open(request.nodeid, static_cast<int>(in.flags));
    if (!handle.ok()) {
      return replyStatus(request.unique, handle.status());
    }
    struct fuse_open_out out {};
    out.fh = handle.value();
    out.open_flags = options.direct_io ? FOPEN_DIRECT_IO : 0;
    reply(request.unique, 0, &out, sizeof(out));
  }

  void handleCreate(const Request& request) {
    struct fuse_create_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    const std::string_view name = nameAt(request, sizeof(in));

    vfs::FileSystem::Handle handle = 0;
    auto inode =
        file_system.create(request.nodeid, name, in.mode, request.uid, request.gid, &handle);
    if (!inode.ok()) {
      return replyStatus(request.unique, inode.status());
    }

    struct {
      struct fuse_entry_out entry;
      struct fuse_open_out open;
    } out{};
    out.entry.nodeid = inode.value().id;
    out.entry.generation = 1;
    splitTimeout(options.entry_timeout, &out.entry.entry_valid, &out.entry.entry_valid_nsec);
    splitTimeout(options.attr_timeout, &out.entry.attr_valid, &out.entry.attr_valid_nsec);
    fillAttr(&out.entry.attr, inode.value());
    out.open.fh = handle;
    out.open.open_flags = options.direct_io ? FOPEN_DIRECT_IO : 0;
    reply(request.unique, 0, &out, sizeof(out));
  }

  void handleRead(const Request& request) {
    struct fuse_read_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    thread_local std::vector<uint8_t> buffer;
    buffer.resize(in.size);
    auto read = file_system.read(in.fh, buffer.data(), in.size, in.offset);
    if (!read.ok()) {
      return replyStatus(request.unique, read.status());
    }
    reply(request.unique, 0, buffer.data(), read.value());
  }

  void handleWrite(const Request& request) {
    struct fuse_write_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    if (request.payload.size() < sizeof(in) + in.size) {
      return replyError(request.unique, -EINVAL);
    }
    auto written =
        file_system.write(in.fh, request.payload.data() + sizeof(in), in.size, in.offset);
    if (!written.ok()) {
      return replyStatus(request.unique, written.status());
    }
    struct fuse_write_out out {};
    out.size = static_cast<uint32_t>(written.value());
    reply(request.unique, 0, &out, sizeof(out));
  }

  void handleStatfs(const Request& request) {
    auto stats = file_system.statfs();
    if (!stats.ok()) {
      return replyStatus(request.unique, stats.status());
    }
    struct fuse_statfs_out out {};
    out.st.blocks = stats.value().total_bytes / 512;
    out.st.bfree = stats.value().free_bytes / 512;
    out.st.bavail = stats.value().free_bytes / 512;
    out.st.files = stats.value().total_inodes;
    out.st.ffree = stats.value().free_inodes;
    out.st.bsize = 512;
    out.st.namelen = 255;
    out.st.frsize = 512;
    reply(request.unique, 0, &out, sizeof(out));
  }

  void handleRelease(const Request& request) {
    struct fuse_release_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    replyStatus(request.unique, file_system.release(in.fh));
  }

  void handleFsync(const Request& request) {
    struct fuse_fsync_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    replyStatus(request.unique, file_system.fsync(in.fh));
  }

  void handleOpendir(const Request& request) {
    auto handle = openDirectory(request.nodeid);
    if (!handle.ok()) {
      return replyStatus(request.unique, handle.status());
    }
    const uint64_t id = next_dir_handle.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> guard(dir_mutex);
      dir_handles[id] = handle.value();
    }
    struct fuse_open_out out {};
    out.fh = id;
    reply(request.unique, 0, &out, sizeof(out));
  }

  void handleReleasedir(const Request& request) {
    struct fuse_release_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    {
      std::lock_guard<std::mutex> guard(dir_mutex);
      dir_handles.erase(in.fh);
    }
    reply(request.unique, 0, nullptr, 0);
  }

  void handleReaddir(const Request& request, bool plus) {
    struct fuse_read_in in {};
    if (!readStruct(request, 0, &in)) {
      return replyError(request.unique, -EINVAL);
    }
    auto handle = findDirectory(in.fh);
    if (handle == nullptr) {
      return replyError(request.unique, -EBADF);
    }

    std::vector<uint8_t> buffer(in.size);
    size_t used = 0;
    size_t index = static_cast<size_t>(in.offset);
    while (index < handle->entries.size()) {
      const meta::DirEntry& entry = handle->entries[index];
      const size_t name_offset = plus ? FUSE_NAME_OFFSET_DIRENTPLUS : FUSE_NAME_OFFSET;
      const size_t entry_size = FUSE_DIRENT_ALIGN(name_offset + entry.name.size());
      if (used + entry_size > buffer.size()) {
        break;
      }

      uint8_t* cursor = buffer.data() + used;
      std::memset(cursor, 0, entry_size);
      if (plus) {
        auto* dirent_plus = reinterpret_cast<struct fuse_direntplus*>(cursor);
        dirent_plus->entry_out.nodeid = entry.ino;
        dirent_plus->entry_out.generation = 1;
        splitTimeout(options.entry_timeout, &dirent_plus->entry_out.entry_valid,
                     &dirent_plus->entry_out.entry_valid_nsec);
        splitTimeout(options.attr_timeout, &dirent_plus->entry_out.attr_valid,
                     &dirent_plus->entry_out.attr_valid_nsec);
        auto inode = file_system.getattr(entry.ino);
        if (inode.ok()) {
          fillAttr(&dirent_plus->entry_out.attr, inode.value());
        } else {
          dirent_plus->entry_out.nodeid = 0;  // tells the kernel to look it up
        }
        dirent_plus->dirent.ino = entry.ino;
        dirent_plus->dirent.off = index + 1;
        dirent_plus->dirent.namelen = static_cast<uint32_t>(entry.name.size());
        dirent_plus->dirent.type = typeToMode(entry.type) >> 12;
        // The entry buffer was zero filled, so the name is terminated.
        // NOLINTNEXTLINE(bugprone-not-null-terminated-result)
        std::memcpy(cursor + FUSE_NAME_OFFSET_DIRENTPLUS, entry.name.data(), entry.name.size());
      } else {
        auto* dirent = reinterpret_cast<struct fuse_dirent*>(cursor);
        dirent->ino = entry.ino;
        dirent->off = index + 1;
        dirent->namelen = static_cast<uint32_t>(entry.name.size());
        dirent->type = typeToMode(entry.type) >> 12;
        // NOLINTNEXTLINE(bugprone-not-null-terminated-result)
        std::memcpy(cursor + FUSE_NAME_OFFSET, entry.name.data(), entry.name.size());
      }

      used += entry_size;
      ++index;
    }
    reply(request.unique, 0, buffer.data(), used);
  }
};

UfuseServer::UfuseServer(vfs::FileSystem& file_system, UfuseOptions options)
    : impl_(std::make_unique<Impl>(file_system, options)) {}

UfuseServer::~UfuseServer() = default;

Status UfuseServer::serve(int fd) {
  impl_->fd = fd;
  impl_->stop_fd = ::eventfd(0, EFD_CLOEXEC);
  if (impl_->stop_fd < 0) {
    return Status::ioError(errnoMessage("eventfd"));
  }

  const size_t worker_count = std::max<size_t>(1, impl_->options.worker_threads);
  impl_->workers.reserve(worker_count);
  for (size_t i = 0; i < worker_count; ++i) {
    impl_->workers.emplace_back([this] { impl_->workerLoop(); });
  }

  const Status status = impl_->readLoop();

  {
    std::lock_guard<std::mutex> guard(impl_->queue_mutex);
    impl_->draining = true;
  }
  impl_->queue_cv.notify_all();
  for (auto& worker : impl_->workers) {
    worker.join();
  }
  impl_->workers.clear();
  return status;
}

void UfuseServer::requestStop() {
  if (impl_->stop_fd < 0) {
    return;
  }
  impl_->stopping.store(true, std::memory_order_release);
  const uint64_t value = 1;
  if (::write(impl_->stop_fd, &value, sizeof(value)) < 0) {
    LITEFS_LOG(Debug, "failed to signal the stop event: %s",
               errnoMessage("write to the stop event").c_str());
  }
}

}  // namespace litefs::fuse
