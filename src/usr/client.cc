#include "litefs/usr/client.h"

#include <algorithm>
#include <deque>
#include <utility>

namespace litefs::usr {
namespace {

constexpr size_t kMaxSymlinkDepth = 40;
constexpr size_t kReaddirPageSize = 1024;

std::deque<std::string> splitPath(std::string_view path) {
  std::deque<std::string> parts;
  size_t index = 0;
  while (index < path.size()) {
    while (index < path.size() && path[index] == '/') {
      ++index;
    }
    const size_t start = index;
    while (index < path.size() && path[index] != '/') {
      ++index;
    }
    if (index > start) {
      parts.emplace_back(path.substr(start, index - start));
    }
  }
  return parts;
}

}  // namespace

void IoBatch::addRead(vfs::FileSystem::Handle handle, void* buffer, size_t size, uint64_t offset) {
  IoRequest request;
  request.handle = handle;
  request.buffer = buffer;
  request.size = size;
  request.offset = offset;
  request.write = false;
  requests_.push_back(request);
}

void IoBatch::addWrite(vfs::FileSystem::Handle handle, const void* buffer, size_t size,
                       uint64_t offset) {
  IoRequest request;
  request.handle = handle;
  request.buffer = const_cast<void*>(buffer);
  request.size = size;
  request.offset = offset;
  request.write = true;
  requests_.push_back(request);
}

Client::Client(vfs::FileSystem& file_system, size_t io_threads)
    : file_system_(file_system),
      pool_(std::make_unique<ThreadPool>(std::max<size_t>(1, io_threads))) {}

// Resolves a path to an inode id, following symbolic links except possibly
// for the last component.  ".." is resolved against the trail of ancestors
// walked so far, so it also works below a symlink that was expanded in place.
Result<meta::InodeId> Client::resolve(std::string_view path, bool follow_last) {
  std::deque<std::string> pending = splitPath(path);
  std::vector<meta::InodeId> trail;
  meta::InodeId current = meta::kRootInodeId;
  size_t links = 0;

  while (!pending.empty()) {
    std::string part = std::move(pending.front());
    pending.pop_front();

    if (part == ".") {
      continue;
    }
    if (part == "..") {
      if (!trail.empty()) {
        current = trail.back();
        trail.pop_back();
      }
      continue;
    }

    auto next = file_system_.lookup(current, part);
    if (!next.ok()) {
      return next.status();
    }
    const meta::InodeId id = next.value();
    if (pending.empty() && !follow_last) {
      return id;
    }

    auto inode = file_system_.getattr(id);
    if (!inode.ok()) {
      return inode.status();
    }
    if (!inode.value().isSymlink()) {
      trail.push_back(current);
      current = id;
      continue;
    }

    if (++links > kMaxSymlinkDepth) {
      return Status{ErrorCode::kLoop, "too many levels of symbolic links"};
    }
    const std::string& target = inode.value().symlink_target;
    std::deque<std::string> expanded = splitPath(target);
    if (!target.empty() && target.front() == '/') {
      trail.clear();
      current = meta::kRootInodeId;
    }
    pending.insert(pending.begin(), std::make_move_iterator(expanded.begin()),
                   std::make_move_iterator(expanded.end()));
  }
  return current;
}

Result<meta::InodeId> Client::parentOf(std::string_view path, std::string* name) {
  while (path.size() > 1 && path.back() == '/') {
    path.remove_suffix(1);
  }
  if (path.empty() || path == "/") {
    return Status::invalidArgument("path does not name an entry");
  }
  const size_t slash = path.find_last_of('/');
  if (slash == std::string_view::npos) {
    *name = std::string(path);
    return meta::kRootInodeId;
  }
  *name = std::string(path.substr(slash + 1));
  if (name->empty()) {
    return Status::invalidArgument("path does not name an entry");
  }
  const std::string_view parent = slash == 0 ? std::string_view("/") : path.substr(0, slash);
  return resolve(parent, /*follow_last=*/true);
}

Result<meta::Inode> Client::stat(std::string_view path) {
  auto id = resolve(path, /*follow_last=*/true);
  if (!id.ok()) {
    return id.status();
  }
  return file_system_.getattr(id.value());
}

Result<meta::Inode> Client::lstat(std::string_view path) {
  auto id = resolve(path, /*follow_last=*/false);
  if (!id.ok()) {
    return id.status();
  }
  return file_system_.getattr(id.value());
}

Result<meta::Inode> Client::create(std::string_view path, uint32_t mode,
                                   vfs::FileSystem::Handle* handle) {
  std::string name;
  auto parent = parentOf(path, &name);
  if (!parent.ok()) {
    return parent.status();
  }
  return file_system_.create(parent.value(), name, mode, /*uid=*/0, /*gid=*/0, handle);
}

Result<meta::Inode> Client::mkdir(std::string_view path, uint32_t mode) {
  std::string name;
  auto parent = parentOf(path, &name);
  if (!parent.ok()) {
    return parent.status();
  }
  return file_system_.mkdir(parent.value(), name, mode, /*uid=*/0, /*gid=*/0);
}

Result<meta::Inode> Client::symlink(std::string_view target, std::string_view path) {
  std::string name;
  auto parent = parentOf(path, &name);
  if (!parent.ok()) {
    return parent.status();
  }
  return file_system_.symlink(parent.value(), name, target, /*uid=*/0, /*gid=*/0);
}

Result<meta::Inode> Client::link(std::string_view target, std::string_view path) {
  auto id = resolve(target, /*follow_last=*/false);
  if (!id.ok()) {
    return id.status();
  }
  std::string name;
  auto parent = parentOf(path, &name);
  if (!parent.ok()) {
    return parent.status();
  }
  return file_system_.link(id.value(), parent.value(), name);
}

Result<std::string> Client::readlink(std::string_view path) {
  auto id = resolve(path, /*follow_last=*/false);
  if (!id.ok()) {
    return id.status();
  }
  return file_system_.readlink(id.value());
}

Status Client::unlink(std::string_view path) {
  std::string name;
  auto parent = parentOf(path, &name);
  if (!parent.ok()) {
    return parent.status();
  }
  return file_system_.unlink(parent.value(), name);
}

Status Client::rmdir(std::string_view path) {
  std::string name;
  auto parent = parentOf(path, &name);
  if (!parent.ok()) {
    return parent.status();
  }
  return file_system_.rmdir(parent.value(), name);
}

Status Client::rename(std::string_view from, std::string_view to, uint32_t flags) {
  std::string old_name;
  auto old_parent = parentOf(from, &old_name);
  if (!old_parent.ok()) {
    return old_parent.status();
  }
  std::string new_name;
  auto new_parent = parentOf(to, &new_name);
  if (!new_parent.ok()) {
    return new_parent.status();
  }
  return file_system_.rename(old_parent.value(), old_name, new_parent.value(), new_name, flags);
}

Status Client::setattr(std::string_view path, const meta::SetAttr& attributes) {
  auto id = resolve(path, /*follow_last=*/true);
  if (!id.ok()) {
    return id.status();
  }
  return file_system_.setattr(id.value(), attributes);
}

Result<std::vector<meta::DirEntry>> Client::readdir(std::string_view path) {
  auto id = resolve(path, /*follow_last=*/true);
  if (!id.ok()) {
    return id.status();
  }
  std::vector<meta::DirEntry> entries;
  std::string cursor;
  while (true) {
    auto page = file_system_.readdir(id.value(), cursor, kReaddirPageSize);
    if (!page.ok()) {
      return page.status();
    }
    if (page.value().empty()) {
      break;
    }
    for (auto& entry : page.value()) {
      cursor = entry.name;
      entries.push_back(std::move(entry));
    }
    if (page.value().size() < kReaddirPageSize) {
      break;
    }
  }
  return entries;
}

Result<vfs::FileSystem::Handle> Client::open(std::string_view path, int flags) {
  auto id = resolve(path, /*follow_last=*/true);
  if (!id.ok()) {
    return id.status();
  }
  return file_system_.open(id.value(), flags);
}

Result<size_t> Client::read(vfs::FileSystem::Handle handle, void* buffer, size_t size,
                            uint64_t offset) {
  return file_system_.read(handle, buffer, size, offset);
}

Result<size_t> Client::write(vfs::FileSystem::Handle handle, const void* buffer, size_t size,
                             uint64_t offset) {
  return file_system_.write(handle, buffer, size, offset);
}

Status Client::fsync(vfs::FileSystem::Handle handle) {
  return file_system_.fsync(handle);
}

Status Client::close(vfs::FileSystem::Handle handle) {
  return file_system_.release(handle);
}

void Client::execute(IoRequest& request) {
  if (request.write) {
    auto written = file_system_.write(request.handle, request.buffer, request.size, request.offset);
    request.status = written.status();
    request.transferred = written.ok() ? written.value() : 0;
    return;
  }
  auto read = file_system_.read(request.handle, request.buffer, request.size, request.offset);
  request.status = read.status();
  request.transferred = read.ok() ? read.value() : 0;
}

void Client::submit(IoBatch& batch) {
  const std::span<IoRequest> requests = batch.requests_;
  if (requests.empty()) {
    return;
  }
  const size_t workers = std::min(requests.size(), pool_->threadCount());
  if (workers <= 1) {
    for (IoRequest& request : requests) {
      execute(request);
    }
    return;
  }
  pool_->parallelFor(workers, [this, requests, workers](size_t worker) {
    for (size_t index = worker; index < requests.size(); index += workers) {
      execute(requests[index]);
    }
  });
}

}  // namespace litefs::usr
