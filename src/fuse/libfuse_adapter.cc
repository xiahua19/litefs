#include "litefs/fuse/libfuse_adapter.h"

#ifndef FUSE_USE_VERSION
#define FUSE_USE_VERSION 312
#endif

#include <fuse3/fuse_lowlevel.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "litefs/common/log.h"

namespace litefs::fuse {

struct LibfuseServer::Impl {
  vfs::FileSystem& file_system;
  LibfuseOptions options;

  std::mutex session_mutex;
  struct fuse_session* session{nullptr};

  using DirSnapshot = std::shared_ptr<const std::vector<meta::DirEntry>>;

  std::mutex dir_mutex;
  std::unordered_map<uint64_t, DirSnapshot> dir_handles;
  std::atomic<uint64_t> next_dir_handle{1};

  Impl(vfs::FileSystem& fs, LibfuseOptions opts) : file_system(fs), options(std::move(opts)) {}

  // -- helpers -------------------------------------------------------------

  static Impl* self(fuse_req_t req) { return static_cast<Impl*>(fuse_req_userdata(req)); }

  static void reply(fuse_req_t req, const Status& status) {
    fuse_reply_err(req, -status.toErrno());
  }

  static uint32_t typeToMode(meta::FileType type) noexcept {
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

  static void fillStat(struct stat* out, const meta::Inode& inode) noexcept {
    std::memset(out, 0, sizeof(*out));
    out->st_ino = inode.id;
    out->st_mode = typeToMode(inode.type) | (inode.mode & 07777U);
    out->st_nlink = inode.nlink;
    out->st_uid = inode.uid;
    out->st_gid = inode.gid;
    out->st_rdev = inode.rdev;
    out->st_size = static_cast<off_t>(inode.size);
    out->st_blksize = 4096;
    out->st_blocks = static_cast<blkcnt_t>((inode.size + 511) / 512);
    out->st_atim.tv_sec = static_cast<time_t>(inode.atime_ns / 1'000'000'000);
    out->st_atim.tv_nsec = static_cast<long>(inode.atime_ns % 1'000'000'000);
    out->st_mtim.tv_sec = static_cast<time_t>(inode.mtime_ns / 1'000'000'000);
    out->st_mtim.tv_nsec = static_cast<long>(inode.mtime_ns % 1'000'000'000);
    out->st_ctim.tv_sec = static_cast<time_t>(inode.ctime_ns / 1'000'000'000);
    out->st_ctim.tv_nsec = static_cast<long>(inode.ctime_ns % 1'000'000'000);
  }

  void replyEntry(fuse_req_t req, const meta::Inode& inode) const {
    struct fuse_entry_param entry {};
    entry.ino = inode.id;
    entry.generation = 1;
    entry.attr_timeout = options.attr_timeout;
    entry.entry_timeout = options.entry_timeout;
    fillStat(&entry.attr, inode);
    fuse_reply_entry(req, &entry);
  }

  void replyAttr(fuse_req_t req, const meta::Inode& inode) const {
    struct stat attributes {};
    fillStat(&attributes, inode);
    fuse_reply_attr(req, &attributes, options.attr_timeout);
  }

  Result<DirSnapshot> snapshotDirectory(meta::InodeId id) {
    auto inode = file_system.getattr(id);
    if (!inode.ok()) {
      return inode.status();
    }
    if (!inode.value().isDirectory()) {
      return Status::notDirectory("inode is not a directory");
    }

    auto entries = std::make_shared<std::vector<meta::DirEntry>>();
    entries->push_back(meta::DirEntry{".", id, meta::FileType::kDirectory});
    entries->push_back(meta::DirEntry{"..", inode.value().parent, meta::FileType::kDirectory});

    std::string cursor;
    while (true) {
      auto page = file_system.readdir(id, cursor, 1024);
      if (!page.ok()) {
        return page.status();
      }
      if (page.value().empty()) {
        break;
      }
      for (auto& entry : page.value()) {
        cursor = entry.name;
        entries->push_back(std::move(entry));
      }
      if (page.value().size() < 1024) {
        break;
      }
    }
    return DirSnapshot(std::move(entries));
  }

  // -- callbacks -----------------------------------------------------------

  static void onInit(void* userdata, struct fuse_conn_info* conn) {
    auto* impl = static_cast<Impl*>(userdata);
    conn->max_write = static_cast<unsigned int>(impl->options.max_write);
    conn->max_read = static_cast<unsigned int>(impl->options.max_read);
    conn->max_readahead = static_cast<unsigned int>(impl->options.max_readahead);
    conn->max_background = impl->options.max_background;
    conn->congestion_threshold = impl->options.max_background * 3 / 4;
    conn->time_gran = 1;

    const unsigned int wanted[] = {
        FUSE_CAP_ASYNC_READ,      FUSE_CAP_ATOMIC_O_TRUNC, FUSE_CAP_AUTO_INVAL_DATA,
        FUSE_CAP_PARALLEL_DIROPS, FUSE_CAP_ASYNC_DIO,      FUSE_CAP_READDIRPLUS,
    };
    for (const unsigned int capability : wanted) {
      if ((conn->capable & capability) != 0) {
        conn->want |= capability;
      }
    }
    if (!impl->options.readdir_plus) {
      conn->want &= ~static_cast<unsigned int>(FUSE_CAP_READDIRPLUS);
    }
    LITEFS_LOG(Info, "libfuse session initialised: max_write=%u max_background=%u", conn->max_write,
               conn->max_background);
  }

  static void onDestroy(void* /*userdata*/) { LITEFS_LOG(Info, "libfuse session destroyed"); }

  static void onLookup(fuse_req_t req, fuse_ino_t parent, const char* name) {
    Impl* impl = self(req);
    auto ino = impl->file_system.lookup(parent, name);
    if (!ino.ok()) {
      return reply(req, ino.status());
    }
    auto inode = impl->file_system.getattr(ino.value());
    if (!inode.ok()) {
      return reply(req, inode.status());
    }
    impl->replyEntry(req, inode.value());
  }

  static void onForget(fuse_req_t req, fuse_ino_t /*ino*/, uint64_t /*nlookup*/) {
    // Inode lifetime is owned by the metadata store; the kernel only tells us
    // that it dropped a dentry.
    fuse_reply_none(req);
  }

  static void onForgetMulti(fuse_req_t req, size_t /*count*/,
                            struct fuse_forget_data* /*forget_data*/) {
    fuse_reply_none(req);
  }

  static void onGetattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* /*fi*/) {
    Impl* impl = self(req);
    auto inode = impl->file_system.getattr(ino);
    if (!inode.ok()) {
      return reply(req, inode.status());
    }
    impl->replyAttr(req, inode.value());
  }

  static void onSetattr(fuse_req_t req, fuse_ino_t ino, struct stat* attributes, int to_set,
                        struct fuse_file_info* /*fi*/) {
    Impl* impl = self(req);
    meta::SetAttr update;
    if ((to_set & FUSE_SET_ATTR_MODE) != 0) {
      update.mode = static_cast<uint32_t>(attributes->st_mode) & 07777U;
    }
    if ((to_set & FUSE_SET_ATTR_UID) != 0) {
      update.uid = static_cast<uint32_t>(attributes->st_uid);
    }
    if ((to_set & FUSE_SET_ATTR_GID) != 0) {
      update.gid = static_cast<uint32_t>(attributes->st_gid);
    }
    if ((to_set & FUSE_SET_ATTR_SIZE) != 0) {
      update.size = static_cast<uint64_t>(attributes->st_size);
    }
    if ((to_set & FUSE_SET_ATTR_ATIME_NOW) != 0) {
      update.atime_ns = meta::currentTimeNanos();
    } else if ((to_set & FUSE_SET_ATTR_ATIME) != 0) {
      update.atime_ns = static_cast<int64_t>(attributes->st_atim.tv_sec) * 1'000'000'000 +
                        attributes->st_atim.tv_nsec;
    }
    if ((to_set & FUSE_SET_ATTR_MTIME_NOW) != 0) {
      update.mtime_ns = meta::currentTimeNanos();
    } else if ((to_set & FUSE_SET_ATTR_MTIME) != 0) {
      update.mtime_ns = static_cast<int64_t>(attributes->st_mtim.tv_sec) * 1'000'000'000 +
                        attributes->st_mtim.tv_nsec;
    }

    const Status status = impl->file_system.setattr(ino, update);
    if (!status.ok()) {
      return reply(req, status);
    }
    auto inode = impl->file_system.getattr(ino);
    if (!inode.ok()) {
      return reply(req, inode.status());
    }
    impl->replyAttr(req, inode.value());
  }

  static void onReadlink(fuse_req_t req, fuse_ino_t ino) {
    Impl* impl = self(req);
    auto target = impl->file_system.readlink(ino);
    if (!target.ok()) {
      return reply(req, target.status());
    }
    fuse_reply_readlink(req, target.value().c_str());
  }

  static void onSymlink(fuse_req_t req, const char* link, fuse_ino_t parent, const char* name) {
    Impl* impl = self(req);
    const struct fuse_ctx* context = fuse_req_ctx(req);
    auto inode = impl->file_system.symlink(parent, name, link, context->uid, context->gid);
    if (!inode.ok()) {
      return reply(req, inode.status());
    }
    impl->replyEntry(req, inode.value());
  }

  static void onMknod(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode,
                      dev_t /*rdev*/) {
    Impl* impl = self(req);
    if ((mode & S_IFMT) != S_IFREG && (mode & S_IFMT) != 0) {
      fuse_reply_err(req, ENOSYS);  // device nodes are not supported
      return;
    }
    const struct fuse_ctx* context = fuse_req_ctx(req);
    auto inode = impl->file_system.create(parent, name, static_cast<uint32_t>(mode), context->uid,
                                          context->gid, nullptr);
    if (!inode.ok()) {
      return reply(req, inode.status());
    }
    impl->replyEntry(req, inode.value());
  }

  static void onMkdir(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode) {
    Impl* impl = self(req);
    const struct fuse_ctx* context = fuse_req_ctx(req);
    auto inode = impl->file_system.mkdir(parent, name, static_cast<uint32_t>(mode), context->uid,
                                         context->gid);
    if (!inode.ok()) {
      return reply(req, inode.status());
    }
    impl->replyEntry(req, inode.value());
  }

  static void onUnlink(fuse_req_t req, fuse_ino_t parent, const char* name) {
    Impl* impl = self(req);
    reply(req, impl->file_system.unlink(parent, name));
  }

  static void onRmdir(fuse_req_t req, fuse_ino_t parent, const char* name) {
    Impl* impl = self(req);
    reply(req, impl->file_system.rmdir(parent, name));
  }

  static void onRename(fuse_req_t req, fuse_ino_t parent, const char* name, fuse_ino_t newparent,
                       const char* newname, unsigned int flags) {
    Impl* impl = self(req);
    reply(req, impl->file_system.rename(parent, name, newparent, newname, flags));
  }

  static void onLink(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent, const char* newname) {
    Impl* impl = self(req);
    auto inode = impl->file_system.link(ino, newparent, newname);
    if (!inode.ok()) {
      return reply(req, inode.status());
    }
    impl->replyEntry(req, inode.value());
  }

  static void onOpen(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi) {
    Impl* impl = self(req);
    auto handle = impl->file_system.open(ino, fi->flags);
    if (!handle.ok()) {
      return reply(req, handle.status());
    }
    fi->fh = handle.value();
    if (impl->options.direct_io) {
      fi->direct_io = 1;
    }
    fuse_reply_open(req, fi);
  }

  static void onCreate(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode,
                       struct fuse_file_info* fi) {
    Impl* impl = self(req);
    const struct fuse_ctx* context = fuse_req_ctx(req);
    vfs::FileSystem::Handle handle = 0;
    auto inode = impl->file_system.create(parent, name, static_cast<uint32_t>(mode), context->uid,
                                          context->gid, &handle);
    if (!inode.ok()) {
      return reply(req, inode.status());
    }
    fi->fh = handle;
    if (impl->options.direct_io) {
      fi->direct_io = 1;
    }
    struct fuse_entry_param entry {};
    entry.ino = inode.value().id;
    entry.generation = 1;
    entry.attr_timeout = impl->options.attr_timeout;
    entry.entry_timeout = impl->options.entry_timeout;
    fillStat(&entry.attr, inode.value());
    fuse_reply_create(req, &entry, fi);
  }

  static void onRead(fuse_req_t req, fuse_ino_t /*ino*/, size_t size, off_t offset,
                     struct fuse_file_info* fi) {
    Impl* impl = self(req);
    thread_local std::vector<uint8_t> buffer;
    buffer.resize(size);
    auto read = impl->file_system.read(fi->fh, buffer.data(), size, static_cast<uint64_t>(offset));
    if (!read.ok()) {
      return reply(req, read.status());
    }
    fuse_reply_buf(req, reinterpret_cast<const char*>(buffer.data()), read.value());
  }

  static void onWrite(fuse_req_t req, fuse_ino_t /*ino*/, const char* buffer, size_t size,
                      off_t offset, struct fuse_file_info* fi) {
    Impl* impl = self(req);
    auto written = impl->file_system.write(fi->fh, buffer, size, static_cast<uint64_t>(offset));
    if (!written.ok()) {
      return reply(req, written.status());
    }
    fuse_reply_write(req, written.value());
  }

  static void onFlush(fuse_req_t req, fuse_ino_t /*ino*/, struct fuse_file_info* /*fi*/) {
    fuse_reply_err(req, 0);
  }

  static void onRelease(fuse_req_t req, fuse_ino_t /*ino*/, struct fuse_file_info* fi) {
    Impl* impl = self(req);
    reply(req, impl->file_system.release(fi->fh));
  }

  static void onFsync(fuse_req_t req, fuse_ino_t /*ino*/, int /*datasync*/,
                      struct fuse_file_info* fi) {
    Impl* impl = self(req);
    reply(req, impl->file_system.fsync(fi->fh));
  }

  static void onFsyncdir(fuse_req_t req, fuse_ino_t /*ino*/, int /*datasync*/,
                         struct fuse_file_info* /*fi*/) {
    fuse_reply_err(req, 0);
  }

  static void onStatfs(fuse_req_t req, fuse_ino_t /*ino*/) {
    Impl* impl = self(req);
    auto stats = impl->file_system.statfs();
    if (!stats.ok()) {
      return reply(req, stats.status());
    }
    const uint32_t block = stats.value().block_size == 0 ? 4096 : stats.value().block_size;
    struct statvfs out {};
    out.f_bsize = block;
    out.f_frsize = block;
    out.f_blocks = stats.value().total_bytes / block;
    out.f_bfree = stats.value().free_bytes / block;
    out.f_bavail = stats.value().free_bytes / block;
    out.f_files = stats.value().total_inodes;
    out.f_ffree = stats.value().free_inodes;
    out.f_namemax = 255;
    fuse_reply_statfs(req, &out);
  }

  static void onAccess(fuse_req_t req, fuse_ino_t /*ino*/, int /*mask*/) {
    // Permission enforcement is delegated to the kernel; mount with
    // default_permissions to have it check the attributes we report.
    fuse_reply_err(req, 0);
  }

  static void onOpendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi) {
    Impl* impl = self(req);
    auto entries = impl->snapshotDirectory(ino);
    if (!entries.ok()) {
      return reply(req, entries.status());
    }
    const uint64_t handle = impl->next_dir_handle.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> guard(impl->dir_mutex);
      impl->dir_handles[handle] = std::move(entries).value();
    }
    fi->fh = handle;
    fuse_reply_open(req, fi);
  }

  static void onReaddir(fuse_req_t req, fuse_ino_t /*ino*/, size_t size, off_t offset,
                        struct fuse_file_info* fi) {
    Impl* impl = self(req);
    DirSnapshot entries;
    {
      std::lock_guard<std::mutex> guard(impl->dir_mutex);
      const auto it = impl->dir_handles.find(fi->fh);
      if (it == impl->dir_handles.end()) {
        fuse_reply_err(req, EBADF);
        return;
      }
      entries = it->second;
    }

    std::vector<char> buffer(size);
    size_t used = 0;
    for (size_t index = static_cast<size_t>(offset); index < entries->size(); ++index) {
      const meta::DirEntry& entry = (*entries)[index];
      struct stat attributes {};
      attributes.st_ino = entry.ino;
      attributes.st_mode = typeToMode(entry.type);
      const size_t entry_size =
          fuse_add_direntry(req, buffer.data() + used, size - used, entry.name.c_str(), &attributes,
                            static_cast<off_t>(index + 1));
      if (entry_size > size - used) {
        break;
      }
      used += entry_size;
    }
    fuse_reply_buf(req, buffer.data(), used);
  }

  static void onReaddirPlus(fuse_req_t req, fuse_ino_t /*ino*/, size_t size, off_t offset,
                            struct fuse_file_info* fi) {
    Impl* impl = self(req);
    DirSnapshot entries;
    {
      std::lock_guard<std::mutex> guard(impl->dir_mutex);
      const auto it = impl->dir_handles.find(fi->fh);
      if (it == impl->dir_handles.end()) {
        fuse_reply_err(req, EBADF);
        return;
      }
      entries = it->second;
    }

    std::vector<char> buffer(size);
    size_t used = 0;
    for (size_t index = static_cast<size_t>(offset); index < entries->size(); ++index) {
      const meta::DirEntry& entry = (*entries)[index];
      struct fuse_entry_param parameters {};
      parameters.ino = entry.ino;
      parameters.generation = 1;
      parameters.attr_timeout = impl->options.attr_timeout;
      parameters.entry_timeout = impl->options.entry_timeout;
      auto inode = impl->file_system.getattr(entry.ino);
      if (inode.ok()) {
        fillStat(&parameters.attr, inode.value());
      } else {
        parameters.ino = 0;  // tells the kernel to look the entry up instead
      }
      const size_t entry_size =
          fuse_add_direntry_plus(req, buffer.data() + used, size - used, entry.name.c_str(),
                                 &parameters, static_cast<off_t>(index + 1));
      if (entry_size > size - used) {
        break;
      }
      used += entry_size;
    }
    fuse_reply_buf(req, buffer.data(), used);
  }

  static void onReleasedir(fuse_req_t req, fuse_ino_t /*ino*/, struct fuse_file_info* fi) {
    Impl* impl = self(req);
    {
      std::lock_guard<std::mutex> guard(impl->dir_mutex);
      impl->dir_handles.erase(fi->fh);
    }
    fuse_reply_err(req, 0);
  }

  static struct fuse_lowlevel_ops makeOps() {
    struct fuse_lowlevel_ops ops {};
    ops.init = onInit;
    ops.destroy = onDestroy;
    ops.lookup = onLookup;
    ops.forget = onForget;
    ops.forget_multi = onForgetMulti;
    ops.getattr = onGetattr;
    ops.setattr = onSetattr;
    ops.readlink = onReadlink;
    ops.symlink = onSymlink;
    ops.mknod = onMknod;
    ops.mkdir = onMkdir;
    ops.unlink = onUnlink;
    ops.rmdir = onRmdir;
    ops.rename = onRename;
    ops.link = onLink;
    ops.open = onOpen;
    ops.read = onRead;
    ops.write = onWrite;
    ops.flush = onFlush;
    ops.release = onRelease;
    ops.fsync = onFsync;
    ops.fsyncdir = onFsyncdir;
    ops.opendir = onOpendir;
    ops.readdir = onReaddir;
    ops.readdirplus = onReaddirPlus;
    ops.releasedir = onReleasedir;
    ops.statfs = onStatfs;
    ops.access = onAccess;
    ops.create = onCreate;
    return ops;
  }
};

LibfuseServer::LibfuseServer(vfs::FileSystem& file_system, LibfuseOptions options)
    : impl_(std::make_unique<Impl>(file_system, std::move(options))) {}

LibfuseServer::~LibfuseServer() = default;

Status LibfuseServer::serve() {
  struct fuse_args args = FUSE_ARGS_INIT(0, nullptr);
  fuse_opt_add_arg(&args, "litefs");

  std::string mount_options;
  mount_options.append("fsname=litefs,subtype=litefs");
  if (impl_->options.allow_other) {
    mount_options.append(",allow_other");
  }
  if (impl_->options.default_permissions) {
    mount_options.append(",default_permissions");
  }
  mount_options.append(",max_read=").append(std::to_string(impl_->options.max_read));
  fuse_opt_add_arg(&args, ("-o" + mount_options).c_str());
  if (impl_->options.debug) {
    fuse_opt_add_arg(&args, "-d");
  }

  const struct fuse_lowlevel_ops ops = Impl::makeOps();
  struct fuse_session* session = fuse_session_new(&args, &ops, sizeof(ops), impl_.get());
  fuse_opt_free_args(&args);
  if (session == nullptr) {
    return Status::ioError("fuse_session_new failed");
  }
  {
    std::lock_guard<std::mutex> guard(impl_->session_mutex);
    impl_->session = session;
  }

  Status result = Status::success();
  if (fuse_set_signal_handlers(session) != 0) {
    result = Status::ioError("cannot install the libfuse signal handlers");
  } else if (fuse_session_mount(session, impl_->options.mountpoint.c_str()) != 0) {
    result = Status::ioError("cannot mount on " + impl_->options.mountpoint);
  } else {
    struct fuse_loop_config* config = fuse_loop_cfg_create();
    fuse_loop_cfg_set_clone_fd(config, 1);
    fuse_loop_cfg_set_max_threads(config, static_cast<unsigned int>(impl_->options.worker_threads));
    fuse_loop_cfg_set_idle_threads(config,
                                   static_cast<unsigned int>(impl_->options.worker_threads));
    const int loop = fuse_session_loop_mt(session, config);
    fuse_loop_cfg_destroy(config);
    if (loop < 0) {
      result = Status::ioError("libfuse event loop failed: " + std::to_string(-loop));
    }
    fuse_session_unmount(session);
    fuse_remove_signal_handlers(session);
  }

  {
    std::lock_guard<std::mutex> guard(impl_->session_mutex);
    impl_->session = nullptr;
  }
  fuse_session_destroy(session);
  return result;
}

void LibfuseServer::requestStop() {
  std::lock_guard<std::mutex> guard(impl_->session_mutex);
  if (impl_->session != nullptr) {
    fuse_session_exit(impl_->session);
  }
}

}  // namespace litefs::fuse
