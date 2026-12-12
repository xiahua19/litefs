#include "litefs/vfs/file_system.h"

#include <fcntl.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <cstring>
#include <utility>

#include "litefs/common/log.h"
#include "litefs/storage/local_storage_client.h"

namespace litefs::vfs {
namespace {

size_t hashInode(meta::InodeId id) noexcept {
  return static_cast<size_t>(id * 0x9e3779b97f4a7c15ULL);
}

}  // namespace

FileSystem::FileSystem(FileSystemOptions options) : options_(std::move(options)) {}

FileSystem::~FileSystem() = default;

storage::ChunkId FileSystem::chunkIdFor(meta::InodeId inode, uint64_t offset,
                                        uint32_t chunk_size) noexcept {
  return storage::ChunkId::make(0, inode, 0, static_cast<uint32_t>(offset / chunk_size));
}

Result<std::unique_ptr<FileSystem>> FileSystem::open(FileSystemOptions options) {
  if (options.meta_directory.empty() || options.data_directory.empty()) {
    return Status::invalidArgument("meta_directory and data_directory are required");
  }
  if (options.block_size == 0 || options.chunk_size == 0 ||
      options.chunk_size % options.block_size != 0) {
    return Status::invalidArgument("chunk_size must be a positive multiple of block_size");
  }

  std::unique_ptr<FileSystem> file_system(new FileSystem(std::move(options)));

  kv::MvccStoreOptions store_options;
  store_options.directory = file_system->options_.meta_directory;
  store_options.sync_on_commit = file_system->options_.sync_metadata;
  file_system->store_ = std::make_unique<kv::MvccStore>(store_options);
  LITEFS_RETURN_IF_ERROR(file_system->store_->open());

  file_system->metadata_ = std::make_unique<meta::LocalMetadataService>(*file_system->store_);
  auto root = file_system->metadata_->getattr(meta::kRootInodeId);
  if (!root.ok()) {
    if (root.status().code() != ErrorCode::kNotFound) {
      return root.status();
    }
    LITEFS_RETURN_IF_ERROR(file_system->metadata_->format());
  }

  storage::LocalChunkStoreOptions chunk_options;
  chunk_options.directory = file_system->options_.data_directory;
  chunk_options.chunk_size = file_system->options_.chunk_size;
  chunk_options.block_size = file_system->options_.block_size;
  chunk_options.fd_cache_size = file_system->options_.fd_cache_size;
  file_system->chunk_store_ = std::make_shared<storage::LocalChunkStore>(1, chunk_options);
  LITEFS_RETURN_IF_ERROR(file_system->chunk_store_->open());

  file_system->io_pool_ = std::make_shared<ThreadPool>(file_system->options_.io_threads);
  file_system->storage_client_ = std::make_unique<storage::LocalStorageClient>(
      file_system->chunk_store_, file_system->io_pool_);

  // Reclaim inodes that lost their last link while a handle was still open.
  auto orphans = file_system->metadata_->listOrphans();
  if (!orphans.ok()) {
    return orphans.status();
  }
  for (const meta::InodeId id : orphans.value()) {
    const Status status = file_system->reapInode(id);
    if (!status.ok()) {
      LITEFS_LOG(Warn, "failed to reclaim orphaned inode %llu: %s",
                 static_cast<unsigned long long>(id), status.toString().c_str());
    }
  }

  return file_system;
}

std::shared_ptr<FileSystem::OpenFile> FileSystem::findHandle(Handle handle) {
  std::lock_guard<std::mutex> guard(handles_mutex_);
  const auto it = handles_.find(handle);
  return it == handles_.end() ? nullptr : it->second;
}

Result<FileSystem::Handle> FileSystem::registerHandle(meta::InodeId id, int flags) {
  auto file = std::make_shared<OpenFile>();
  file->ino = id;
  file->flags = flags;
  const Handle handle = next_handle_.fetch_add(1, std::memory_order_relaxed);

  std::lock_guard<std::mutex> guard(handles_mutex_);
  handles_[handle] = std::move(file);
  open_counts_[id] += 1;
  return handle;
}

Result<uint64_t> FileSystem::fileSize(meta::InodeId id) {
  {
    std::lock_guard<std::mutex> guard(sizes_mutex_);
    const auto it = size_cache_.find(id);
    if (it != size_cache_.end()) {
      return it->second;
    }
  }
  auto inode = metadata_->getattr(id);
  if (!inode.ok()) {
    return inode.status();
  }
  std::lock_guard<std::mutex> guard(sizes_mutex_);
  size_cache_[id] = inode.value().size;
  return inode.value().size;
}

void FileSystem::forgetSize(meta::InodeId id) {
  std::lock_guard<std::mutex> guard(sizes_mutex_);
  size_cache_.erase(id);
}

Result<meta::Inode> FileSystem::getattr(meta::InodeId id) {
  return metadata_->getattr(id);
}

Result<meta::InodeId> FileSystem::lookup(meta::InodeId parent, std::string_view name) {
  return metadata_->lookup(parent, name);
}

Status FileSystem::setattr(meta::InodeId id, const meta::SetAttr& attributes) {
  if (!attributes.size.has_value()) {
    return metadata_->setattr(id, attributes);
  }

  auto inode_lock = inode_locks_.lock(hashInode(id));
  auto current = fileSize(id);
  if (!current.ok()) {
    return current.status();
  }
  const uint64_t old_size = current.value();
  const uint64_t new_size = *attributes.size;

  LITEFS_RETURN_IF_ERROR(metadata_->setattr(id, attributes));
  {
    std::lock_guard<std::mutex> guard(sizes_mutex_);
    size_cache_[id] = new_size;
  }
  return trimChunks(id, old_size, new_size);
}

Status FileSystem::trimChunks(meta::InodeId id, uint64_t old_size, uint64_t new_size) {
  const uint64_t chunk_size = options_.chunk_size;
  const uint64_t keep = (new_size + chunk_size - 1) / chunk_size;
  const uint64_t old_chunks = (old_size + chunk_size - 1) / chunk_size;

  std::vector<storage::ChunkId> doomed;
  for (uint64_t index = keep; index < old_chunks; ++index) {
    doomed.push_back(storage::ChunkId::make(0, id, 0, static_cast<uint32_t>(index)));
  }
  if (!doomed.empty()) {
    LITEFS_RETURN_IF_ERROR(storage_client_->removeChunks(doomed));
  }

  const uint32_t tail = static_cast<uint32_t>(new_size % chunk_size);
  if (tail != 0 && keep > 0) {
    LITEFS_RETURN_IF_ERROR(storage_client_->truncateChunk(
        storage::ChunkId::make(0, id, 0, static_cast<uint32_t>(keep - 1)), tail));
  }
  return Status::success();
}

Result<meta::Inode> FileSystem::create(meta::InodeId parent, std::string_view name, uint32_t mode,
                                       uint32_t uid, uint32_t gid, Handle* handle) {
  meta::Inode attributes;
  attributes.type = meta::FileType::kRegular;
  attributes.mode = mode & 07777U;
  attributes.uid = uid;
  attributes.gid = gid;

  auto created = metadata_->create(parent, name, attributes);
  if (!created.ok()) {
    return created.status();
  }
  if (handle != nullptr) {
    auto opened = registerHandle(created.value().id, O_RDWR | O_CREAT);
    if (!opened.ok()) {
      return opened.status();
    }
    *handle = opened.value();
  }
  return created;
}

Result<meta::Inode> FileSystem::mkdir(meta::InodeId parent, std::string_view name, uint32_t mode,
                                      uint32_t uid, uint32_t gid) {
  meta::Inode attributes;
  attributes.type = meta::FileType::kDirectory;
  attributes.mode = mode & 07777U;
  attributes.uid = uid;
  attributes.gid = gid;
  return metadata_->create(parent, name, attributes);
}

Result<meta::Inode> FileSystem::symlink(meta::InodeId parent, std::string_view name,
                                        std::string_view target, uint32_t uid, uint32_t gid) {
  meta::Inode attributes;
  attributes.type = meta::FileType::kSymlink;
  attributes.mode = 0777;
  attributes.uid = uid;
  attributes.gid = gid;
  attributes.symlink_target = std::string(target);
  return metadata_->create(parent, name, attributes);
}

Result<meta::Inode> FileSystem::link(meta::InodeId target, meta::InodeId new_parent,
                                     std::string_view new_name) {
  return metadata_->link(target, new_parent, new_name);
}

Status FileSystem::unlink(meta::InodeId parent, std::string_view name) {
  auto ino = metadata_->lookup(parent, name);
  if (!ino.ok()) {
    return ino.status();
  }
  LITEFS_RETURN_IF_ERROR(metadata_->unlink(parent, name));
  maybeReap(ino.value());
  return Status::success();
}

Status FileSystem::rmdir(meta::InodeId parent, std::string_view name) {
  auto ino = metadata_->lookup(parent, name);
  if (!ino.ok()) {
    return ino.status();
  }
  LITEFS_RETURN_IF_ERROR(metadata_->rmdir(parent, name));
  maybeReap(ino.value());
  return Status::success();
}

Status FileSystem::rename(meta::InodeId old_parent, std::string_view old_name,
                          meta::InodeId new_parent, std::string_view new_name, uint32_t flags) {
  return metadata_->rename(old_parent, old_name, new_parent, new_name, flags);
}

Result<std::string> FileSystem::readlink(meta::InodeId id) {
  auto inode = metadata_->getattr(id);
  if (!inode.ok()) {
    return inode.status();
  }
  if (!inode.value().isSymlink()) {
    return Status{ErrorCode::kNotSymlink, "inode is not a symbolic link"};
  }
  return inode.value().symlink_target;
}

Result<FileSystem::Handle> FileSystem::open(meta::InodeId id, int flags) {
  auto inode = metadata_->getattr(id);
  if (!inode.ok()) {
    return inode.status();
  }
  const bool writable = (flags & O_ACCMODE) != O_RDONLY;
  if (inode.value().isDirectory() && writable) {
    return Status::isDirectory("cannot open a directory for writing");
  }
  if ((flags & O_TRUNC) != 0 && writable && inode.value().size > 0) {
    meta::SetAttr attributes;
    attributes.size = 0;
    LITEFS_RETURN_IF_ERROR(setattr(id, attributes));
  }
  return registerHandle(id, flags);
}

Result<size_t> FileSystem::read(Handle handle, void* buffer, size_t size, uint64_t offset) {
  auto file = findHandle(handle);
  if (file == nullptr) {
    return Status::notFound("unknown file handle");
  }
  if (size == 0) {
    return size_t{0};
  }
  auto current = fileSize(file->ino);
  if (!current.ok()) {
    return current.status();
  }
  if (offset >= current.value()) {
    return size_t{0};
  }
  const size_t want = static_cast<size_t>(std::min<uint64_t>(size, current.value() - offset));

  auto* out = static_cast<uint8_t*>(buffer);
  std::vector<storage::ReadIo> requests;
  uint64_t position = offset;
  size_t remaining = want;
  uint8_t* cursor = out;
  while (remaining > 0) {
    const uint32_t chunk_offset = static_cast<uint32_t>(position % options_.chunk_size);
    const size_t take = std::min<size_t>(remaining, options_.chunk_size - chunk_offset);
    storage::ReadIo request;
    request.chunk = chunkIdFor(file->ino, position, options_.chunk_size);
    request.offset = chunk_offset;
    request.buffer = MutableByteSpan(cursor, take);
    requests.push_back(request);
    position += take;
    cursor += take;
    remaining -= take;
  }

  storage_client_->batchRead(requests);
  for (const auto& request : requests) {
    if (!request.status.ok()) {
      return request.status;
    }
    if (request.bytes_read < request.buffer.size()) {
      // The chunk is shorter than the file: the gap is a hole.
      std::memset(request.buffer.data() + request.bytes_read, 0,
                  request.buffer.size() - request.bytes_read);
    }
  }
  return want;
}

Result<size_t> FileSystem::write(Handle handle, const void* buffer, size_t size, uint64_t offset) {
  auto file = findHandle(handle);
  if (file == nullptr) {
    return Status::notFound("unknown file handle");
  }
  if ((file->flags & O_ACCMODE) == O_RDONLY) {
    return Status{ErrorCode::kPermissionDenied, "file handle is read-only"};
  }
  if (size == 0) {
    return size_t{0};
  }

  const uint64_t end = offset + size;
  {
    // Only the length update is serialized per inode; the data path below is
    // free to run concurrently with other writers of the same file.
    auto inode_lock = inode_locks_.lock(hashInode(file->ino));
    auto current = fileSize(file->ino);
    if (!current.ok()) {
      return current.status();
    }
    if (end > current.value()) {
      LITEFS_RETURN_IF_ERROR(metadata_->extendSize(file->ino, end));
      std::lock_guard<std::mutex> guard(sizes_mutex_);
      size_cache_[file->ino] = end;
    }
  }

  const auto* data = static_cast<const uint8_t*>(buffer);
  std::vector<storage::WriteIo> requests;
  uint64_t position = offset;
  size_t remaining = size;
  const uint8_t* cursor = data;
  while (remaining > 0) {
    const uint32_t chunk_offset = static_cast<uint32_t>(position % options_.chunk_size);
    const size_t take = std::min<size_t>(remaining, options_.chunk_size - chunk_offset);
    storage::WriteIo request;
    request.chunk = chunkIdFor(file->ino, position, options_.chunk_size);
    request.offset = chunk_offset;
    request.data = ByteSpan(cursor, take);
    requests.push_back(request);
    position += take;
    cursor += take;
    remaining -= take;
  }

  storage_client_->batchWrite(requests);
  for (const auto& request : requests) {
    if (!request.status.ok()) {
      return request.status;
    }
  }

  std::lock_guard<std::mutex> guard(file->dirty_mutex);
  for (const auto& request : requests) {
    file->dirty_chunks.insert(request.chunk);
  }
  return size;
}

Status FileSystem::fsync(Handle handle) {
  auto file = findHandle(handle);
  if (file == nullptr) {
    return Status::notFound("unknown file handle");
  }
  std::vector<storage::ChunkId> dirty;
  {
    std::lock_guard<std::mutex> guard(file->dirty_mutex);
    dirty.assign(file->dirty_chunks.begin(), file->dirty_chunks.end());
    file->dirty_chunks.clear();
  }
  if (!dirty.empty()) {
    LITEFS_RETURN_IF_ERROR(storage_client_->syncChunks(dirty));
  }
  return metadata_->sync();
}

Status FileSystem::release(Handle handle) {
  std::shared_ptr<OpenFile> file;
  bool last_handle = false;
  {
    std::lock_guard<std::mutex> guard(handles_mutex_);
    const auto it = handles_.find(handle);
    if (it == handles_.end()) {
      return Status::notFound("unknown file handle");
    }
    file = it->second;
    handles_.erase(it);

    const auto count = open_counts_.find(file->ino);
    if (count != open_counts_.end()) {
      if (count->second <= 1) {
        open_counts_.erase(count);
        last_handle = true;
      } else {
        count->second -= 1;
      }
    }
  }
  if (last_handle) {
    maybeReap(file->ino);
  }
  return Status::success();
}

void FileSystem::maybeReap(meta::InodeId id) {
  {
    std::lock_guard<std::mutex> guard(handles_mutex_);
    if (open_counts_.find(id) != open_counts_.end()) {
      return;  // still referenced by an open handle
    }
  }
  const Status status = reapInode(id);
  if (!status.ok()) {
    LITEFS_LOG(Warn, "failed to reclaim inode %llu: %s", static_cast<unsigned long long>(id),
               status.toString().c_str());
  }
}

Status FileSystem::reapInode(meta::InodeId id) {
  auto inode = metadata_->getattr(id);
  if (!inode.ok()) {
    return inode.status().code() == ErrorCode::kNotFound ? Status::success() : inode.status();
  }
  if (!inode.value().isOrphan()) {
    return Status::success();
  }

  const uint64_t chunk_count = (inode.value().size + options_.chunk_size - 1) / options_.chunk_size;
  std::vector<storage::ChunkId> doomed;
  doomed.reserve(chunk_count);
  for (uint64_t index = 0; index < chunk_count; ++index) {
    doomed.push_back(storage::ChunkId::make(0, id, 0, static_cast<uint32_t>(index)));
  }
  if (!doomed.empty()) {
    LITEFS_RETURN_IF_ERROR(storage_client_->removeChunks(doomed));
  }
  forgetSize(id);
  return metadata_->removeInode(id);
}

Result<std::vector<meta::DirEntry>> FileSystem::readdir(meta::InodeId directory,
                                                        std::string_view cursor, size_t limit) {
  return metadata_->readdir(directory, cursor, limit);
}

Result<StatFs> FileSystem::statfs() const {
  struct statvfs info {};
  if (::statvfs(options_.data_directory.c_str(), &info) != 0) {
    return Status::ioError("statvfs on the data directory failed");
  }
  StatFs result;
  result.block_size = static_cast<uint32_t>(info.f_bsize);
  result.total_bytes = static_cast<uint64_t>(info.f_blocks) * info.f_frsize;
  result.free_bytes = static_cast<uint64_t>(info.f_bavail) * info.f_frsize;
  // Inode ids are allocated lazily, so there is no fixed inode table.
  result.total_inodes = 1ULL << 40;
  result.free_inodes = result.total_inodes;
  return result;
}

Status FileSystem::sync() {
  return metadata_->sync();
}

Status FileSystem::verifyChunks() {
  auto chunks = chunk_store_->listChunks();
  if (!chunks.ok()) {
    return chunks.status();
  }
  for (const auto& chunk : chunks.value()) {
    const Status status = chunk_store_->verifyChunk(chunk);
    if (!status.ok()) {
      return status;
    }
  }
  return Status::success();
}

Status FileSystem::collectGarbage() {
  auto chunks = chunk_store_->listChunks();
  if (!chunks.ok()) {
    return chunks.status();
  }

  std::unordered_map<meta::InodeId, uint64_t> sizes;
  std::vector<storage::ChunkId> doomed;
  for (const auto& chunk : chunks.value()) {
    const meta::InodeId ino = chunk.inode();
    auto it = sizes.find(ino);
    if (it == sizes.end()) {
      auto inode = metadata_->getattr(ino);
      const uint64_t size = inode.ok() ? inode.value().size : 0;
      it = sizes.emplace(ino, size).first;
    }
    const uint64_t chunk_count = (it->second + options_.chunk_size - 1) / options_.chunk_size;
    if (chunk.index() >= chunk_count) {
      doomed.push_back(chunk);
    }
  }

  if (doomed.empty()) {
    return Status::success();
  }
  LITEFS_LOG(Info, "collecting %zu unreachable chunks", doomed.size());
  return storage_client_->removeChunks(doomed);
}

}  // namespace litefs::vfs
