#include "litefs/storage/local_chunk_store.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "litefs/common/bytes.h"
#include "litefs/common/crc32c.h"
#include "litefs/common/file_util.h"
#include "litefs/common/log.h"

namespace litefs::storage {
namespace {

constexpr uint32_t kChunkMagic = 0x4843464cU;  // "LFCH" in little endian
constexpr uint32_t kChunkFormatVersion = 1;
constexpr size_t kHeaderSize = 32;
constexpr size_t kChecksumSize = 4;
constexpr size_t kShardCount = 256;

std::string encodeHeader(const ChunkInfo& info) {
  std::string out;
  out.reserve(kHeaderSize);
  putFixed32(out, kChunkMagic);
  putFixed32(out, kChunkFormatVersion);
  putFixed32(out, info.capacity);
  putFixed32(out, info.length);
  putFixed32(out, crc32c(asBytes(std::string_view(out.data(), out.size()))));
  putFixed32(out, 0);
  putFixed32(out, 0);
  putFixed32(out, 0);
  return out;
}

Result<ChunkInfo> decodeHeader(std::string_view raw) {
  if (raw.size() < kHeaderSize) {
    return Status::corruption("chunk header is truncated");
  }
  if (getFixed32(raw, 0) != kChunkMagic) {
    return Status::corruption("chunk header magic mismatch");
  }
  if (getFixed32(raw, 4) != kChunkFormatVersion) {
    return Status::corruption("unsupported chunk format version");
  }
  if (getFixed32(raw, 16) != crc32c(asBytes(raw.substr(0, 16)))) {
    return Status::corruption("chunk header checksum mismatch");
  }
  ChunkInfo info;
  info.capacity = getFixed32(raw, 8);
  info.length = getFixed32(raw, 12);
  if (info.length > info.capacity) {
    return Status::corruption("chunk length exceeds its capacity");
  }
  return info;
}

std::vector<uint8_t>& threadLocalScratch() {
  thread_local std::vector<uint8_t> scratch;
  return scratch;
}

uint64_t blockDataOffset(uint64_t block_index, uint32_t block_size) {
  return kHeaderSize + block_index * (static_cast<uint64_t>(block_size) + kChecksumSize);
}

bool isAllZero(const uint8_t* data, size_t size) noexcept {
  return std::all_of(data, data + size, [](uint8_t value) { return value == 0; });
}

// Reads up to `size` bytes at `offset`, stopping at the end of the file.  A
// block that was never written is simply absent, which is how holes inside a
// chunk are represented, so a short read is not an error here.
Status preadAvailable(int fd, uint8_t* out, size_t size, uint64_t offset, size_t* transferred) {
  size_t done = 0;
  while (done < size) {
    const ssize_t n = ::pread(fd, out + done, size - done, static_cast<off_t>(offset + done));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::ioError(errnoMessage("pread chunk block"));
    }
    if (n == 0) {
      break;
    }
    done += static_cast<size_t>(n);
  }
  *transferred = done;
  return Status::success();
}

// Loads block `block_index` into `data`, which must hold block_size bytes.
// `present` is false when the block is a hole; its contents are then left
// untouched, so callers decide how to fill them.  A block that is present but
// incomplete or mis-checksummed is reported as corruption.
Status loadBlock(int fd, uint64_t block_index, uint32_t block_size, uint8_t* data,
                 bool verify_checksum, bool* present) {
  const uint64_t offset = blockDataOffset(block_index, block_size);
  uint8_t stored_checksum[kChecksumSize];
  size_t data_bytes = 0;
  size_t checksum_bytes = 0;
  LITEFS_RETURN_IF_ERROR(preadAvailable(fd, data, block_size, offset, &data_bytes));
  LITEFS_RETURN_IF_ERROR(
      preadAvailable(fd, stored_checksum, kChecksumSize, offset + block_size, &checksum_bytes));

  if (data_bytes == 0 && checksum_bytes == 0) {
    *present = false;  // beyond the end of the file
    return Status::success();
  }
  if (data_bytes != block_size || checksum_bytes != kChecksumSize) {
    return Status::corruption("block " + std::to_string(block_index) + " is truncated");
  }
  // A block that was skipped by a write landing further on is a hole inside
  // the file: the file system returns zeroes for it and its checksum slot was
  // never written.  A block that really was written carries the CRC of its
  // data, which is never zero, so this cannot hide a damaged block.
  if (loadFixed32(stored_checksum) == 0 && isAllZero(data, block_size)) {
    *present = false;
    return Status::success();
  }
  if (verify_checksum && loadFixed32(stored_checksum) != crc32c(ByteSpan(data, block_size))) {
    return Status::corruption("block " + std::to_string(block_index) + " checksum mismatch");
  }
  *present = true;
  return Status::success();
}

// Writes `length` bytes at `in_block_offset` of a block.  A write that covers
// the whole block goes straight to disk; anything else is a read-modify-write
// so that the block checksum stays valid.
Status writeBlockData(int fd, uint64_t block_index, uint32_t in_block_offset, const uint8_t* data,
                      uint32_t length, uint32_t chunk_length, uint32_t block_size) {
  const uint64_t offset = blockDataOffset(block_index, block_size);
  uint8_t checksum[kChecksumSize];

  if (in_block_offset == 0 && length == block_size) {
    storeFixed32(checksum, crc32c(ByteSpan(data, block_size)));
    const struct iovec iov[2] = {{const_cast<uint8_t*>(data), block_size},
                                 {checksum, kChecksumSize}};
    return pwritevFully(fd, iov, 2, offset);
  }

  auto& scratch = threadLocalScratch();
  scratch.resize(block_size);
  const uint64_t block_start = block_index * block_size;
  bool present = false;
  if (block_start < chunk_length) {
    // Only blocks below the chunk length may be read back: a block beyond it
    // may be the remains of a write that never completed.
    LITEFS_RETURN_IF_ERROR(
        loadBlock(fd, block_index, block_size, scratch.data(), /*verify_checksum=*/true, &present));
  }
  if (!present) {
    std::fill(scratch.begin(), scratch.end(), static_cast<uint8_t>(0));
  }

  std::memcpy(scratch.data() + in_block_offset, data, length);
  storeFixed32(checksum, crc32c(ByteSpan(scratch.data(), block_size)));
  const struct iovec iov[2] = {{scratch.data(), block_size}, {checksum, kChecksumSize}};
  return pwritevFully(fd, iov, 2, offset);
}

}  // namespace

// LRU cache of open chunk files.
class LocalChunkStore::FileCache {
 public:
  explicit FileCache(size_t capacity) : capacity_(capacity == 0 ? 1 : capacity) {}

  ~FileCache() {
    for (const auto& entry : lru_) {
      ::close(entry.second);
    }
  }

  FileCache(const FileCache&) = delete;
  FileCache& operator=(const FileCache&) = delete;

  int find(const ChunkId& chunk) {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto it = index_.find(chunk);
    if (it == index_.end()) {
      return -1;
    }
    lru_.splice(lru_.begin(), lru_, it->second);
    return it->second->second;
  }

  void insert(const ChunkId& chunk, int fd) {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto existing = index_.find(chunk);
    if (existing != index_.end()) {
      lru_.splice(lru_.begin(), lru_, existing->second);
      return;
    }
    lru_.emplace_front(chunk, fd);
    index_[chunk] = lru_.begin();
    while (lru_.size() > capacity_) {
      const auto victim = std::prev(lru_.end());
      index_.erase(victim->first);
      ::close(victim->second);
      lru_.erase(victim);
    }
  }

  void erase(const ChunkId& chunk) {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto it = index_.find(chunk);
    if (it == index_.end()) {
      return;
    }
    ::close(it->second->second);
    lru_.erase(it->second);
    index_.erase(it);
  }

 private:
  using Entry = std::pair<ChunkId, int>;
  std::mutex mutex_;
  size_t capacity_;
  std::list<Entry> lru_;
  std::unordered_map<ChunkId, std::list<Entry>::iterator, ChunkIdHash> index_;
};

LocalChunkStore::LocalChunkStore(TargetId id, LocalChunkStoreOptions options)
    : id_(id),
      options_(std::move(options)),
      cache_(std::make_unique<FileCache>(options_.fd_cache_size)) {}

LocalChunkStore::~LocalChunkStore() = default;

Status LocalChunkStore::open() {
  if (open_) {
    return Status::invalidArgument("chunk store is already open");
  }
  if (options_.directory.empty()) {
    return Status::invalidArgument("chunk store directory is empty");
  }
  if (options_.block_size == 0 || options_.chunk_size == 0 ||
      options_.chunk_size % options_.block_size != 0) {
    return Status::invalidArgument("chunk size must be a positive multiple of the block size");
  }
  LITEFS_RETURN_IF_ERROR(makeDirectories(options_.directory + "/shards"));
  for (size_t shard = 0; shard < kShardCount; ++shard) {
    char name[8];
    std::snprintf(name, sizeof(name), "%02zx", shard);
    LITEFS_RETURN_IF_ERROR(makeDirectories(options_.directory + "/shards/" + name));
  }
  open_ = true;
  return Status::success();
}

std::string LocalChunkStore::chunkPath(const ChunkId& chunk) const {
  const uint8_t shard = static_cast<uint8_t>(chunk.bytes[7] ^ chunk.bytes[15]);
  char name[8];
  std::snprintf(name, sizeof(name), "%02x", shard);
  return options_.directory + "/shards/" + name + "/" + chunk.toHex() + ".chk";
}

Status LocalChunkStore::readHeader(int fd, ChunkInfo* info) {
  char raw[kHeaderSize];
  const ssize_t n = ::pread(fd, raw, kHeaderSize, 0);
  if (n < 0) {
    return Status::ioError(errnoMessage("pread chunk header"));
  }
  if (static_cast<size_t>(n) < kHeaderSize) {
    return Status::corruption("chunk header is missing");
  }
  auto decoded = decodeHeader(std::string_view(raw, kHeaderSize));
  if (!decoded.ok()) {
    return decoded.status();
  }
  *info = decoded.value();
  return Status::success();
}

Status LocalChunkStore::writeHeader(int fd, const ChunkInfo& info) {
  const std::string header = encodeHeader(info);
  return pwriteFully(fd, header.data(), header.size(), 0);
}

Result<int> LocalChunkStore::openChunkFile(const ChunkId& chunk, bool create) {
  if (!open_) {
    return Status::invalidArgument("chunk store is not open");
  }
  if (const int cached = cache_->find(chunk); cached >= 0) {
    return cached;
  }

  const std::string path = chunkPath(chunk);
  const int flags = O_RDWR | O_CLOEXEC | (create ? O_CREAT : 0);
  const int fd = ::open(path.c_str(), flags, 0644);
  if (fd < 0) {
    if (errno == ENOENT) {
      return Status::notFound("chunk " + chunk.toHex() + " does not exist");
    }
    return Status::ioError(errnoMessage(("open " + path).c_str()));
  }

  if (create) {
    struct stat info {};
    if (::fstat(fd, &info) != 0) {
      const Status status = Status::ioError(errnoMessage("fstat chunk"));
      ::close(fd);
      return status;
    }
    if (info.st_size == 0) {
      ChunkInfo fresh;
      fresh.capacity = options_.chunk_size;
      fresh.length = 0;
      const Status status = writeHeader(fd, fresh);
      if (!status.ok()) {
        ::close(fd);
        return status;
      }
    }
  }

  cache_->insert(chunk, fd);
  return fd;
}

Result<ChunkInfo> LocalChunkStore::queryChunk(const ChunkId& chunk) {
  auto lock = chunk_locks_.lockShared(ChunkIdHash{}(chunk));
  auto fd_result = openChunkFile(chunk, /*create=*/false);
  if (!fd_result.ok()) {
    if (fd_result.status().code() == ErrorCode::kNotFound) {
      ChunkInfo empty;
      empty.capacity = options_.chunk_size;
      return empty;
    }
    return fd_result.status();
  }
  ChunkInfo info;
  LITEFS_RETURN_IF_ERROR(readHeader(fd_result.value(), &info));
  return info;
}

Status LocalChunkStore::writeChunk(const ChunkId& chunk, uint32_t offset, ByteSpan data,
                                   const WriteOptions& options) {
  if (data.empty()) {
    return Status::success();
  }
  if (offset > options_.chunk_size || data.size() > options_.chunk_size - offset) {
    return Status::invalidArgument("write exceeds the chunk capacity");
  }

  auto lock = chunk_locks_.lockExclusive(ChunkIdHash{}(chunk));
  auto fd_result = openChunkFile(chunk, /*create=*/true);
  LITEFS_RETURN_IF_ERROR(fd_result.status());
  const int fd = fd_result.value();

  ChunkInfo info;
  LITEFS_RETURN_IF_ERROR(readHeader(fd, &info));

  const uint32_t block_size = options_.block_size;
  uint32_t position = offset;
  uint32_t remaining = static_cast<uint32_t>(data.size());
  const uint8_t* cursor = data.data();
  while (remaining > 0) {
    const uint32_t block_index = position / block_size;
    const uint32_t in_block = position % block_size;
    const uint32_t take = std::min(remaining, block_size - in_block);
    LITEFS_RETURN_IF_ERROR(
        writeBlockData(fd, block_index, in_block, cursor, take, info.length, block_size));
    position += take;
    cursor += take;
    remaining -= take;
  }

  const uint32_t new_length = offset + static_cast<uint32_t>(data.size());
  if (new_length > info.length) {
    info.length = new_length;
    LITEFS_RETURN_IF_ERROR(writeHeader(fd, info));
  }

  if (options.sync && ::fdatasync(fd) != 0) {
    return Status::ioError(errnoMessage("fdatasync chunk"));
  }
  return Status::success();
}

Result<uint32_t> LocalChunkStore::readChunk(const ChunkId& chunk, uint32_t offset,
                                            MutableByteSpan out, const ReadOptions& options) {
  if (out.empty() || offset >= options_.chunk_size) {
    return uint32_t{0};
  }

  auto lock = chunk_locks_.lockShared(ChunkIdHash{}(chunk));
  auto fd_result = openChunkFile(chunk, /*create=*/false);
  if (!fd_result.ok()) {
    if (fd_result.status().code() == ErrorCode::kNotFound) {
      return uint32_t{0};  // a hole
    }
    return fd_result.status();
  }
  const int fd = fd_result.value();

  ChunkInfo info;
  LITEFS_RETURN_IF_ERROR(readHeader(fd, &info));
  if (offset >= info.length) {
    return uint32_t{0};
  }

  const uint32_t block_size = options_.block_size;
  const uint32_t available = std::min(static_cast<uint32_t>(out.size()), info.length - offset);
  uint32_t done = 0;
  uint32_t position = offset;
  while (done < available) {
    const uint32_t block_index = position / block_size;
    const uint32_t in_block = position % block_size;
    const uint32_t take = std::min(available - done, block_size - in_block);

    bool present = false;
    if (in_block == 0 && take == block_size) {
      LITEFS_RETURN_IF_ERROR(loadBlock(fd, block_index, block_size, out.data() + done,
                                       options.verify_checksum, &present));
      if (!present) {
        std::memset(out.data() + done, 0, block_size);
      }
    } else {
      auto& scratch = threadLocalScratch();
      scratch.resize(block_size);
      LITEFS_RETURN_IF_ERROR(loadBlock(fd, block_index, block_size, scratch.data(),
                                       options.verify_checksum, &present));
      if (!present) {
        std::fill(scratch.begin(), scratch.end(), static_cast<uint8_t>(0));
      }
      std::memcpy(out.data() + done, scratch.data() + in_block, take);
    }

    done += take;
    position += take;
  }
  return available;
}

Status LocalChunkStore::truncateChunk(const ChunkId& chunk, uint32_t length) {
  if (length > options_.chunk_size) {
    return Status::invalidArgument("truncate length exceeds the chunk capacity");
  }

  auto lock = chunk_locks_.lockExclusive(ChunkIdHash{}(chunk));
  auto fd_result = openChunkFile(chunk, /*create=*/false);
  if (!fd_result.ok()) {
    if (fd_result.status().code() == ErrorCode::kNotFound && length == 0) {
      return Status::success();
    }
    return fd_result.status();
  }
  const int fd = fd_result.value();

  ChunkInfo info;
  LITEFS_RETURN_IF_ERROR(readHeader(fd, &info));
  if (info.length == length) {
    return Status::success();
  }
  info.length = length;
  LITEFS_RETURN_IF_ERROR(writeHeader(fd, info));

  // Release the blocks that are now entirely beyond the length by cutting the
  // file back to the end of the last retained block.  Absent blocks read as
  // zeroes, which is exactly what a hole means; the file is never extended,
  // so a block never gains a zero checksum by accident.
  const uint32_t block_size = options_.block_size;
  const uint32_t block_count = options_.chunk_size / block_size;
  const uint32_t first_free_block = (length + block_size - 1) / block_size;
  if (first_free_block < block_count) {
    struct stat file_info {};
    if (::fstat(fd, &file_info) != 0) {
      return Status::ioError(errnoMessage("fstat chunk"));
    }
    const uint64_t keep = blockDataOffset(first_free_block, block_size);
    if (keep < static_cast<uint64_t>(file_info.st_size) &&
        ::ftruncate(fd, static_cast<off_t>(keep)) != 0) {
      return Status::ioError(errnoMessage("ftruncate chunk"));
    }
  }
  return Status::success();
}

Status LocalChunkStore::removeChunk(const ChunkId& chunk) {
  auto lock = chunk_locks_.lockExclusive(ChunkIdHash{}(chunk));
  cache_->erase(chunk);
  return removeFileIfExists(chunkPath(chunk));
}

Status LocalChunkStore::syncChunk(const ChunkId& chunk) {
  auto lock = chunk_locks_.lockShared(ChunkIdHash{}(chunk));
  auto fd_result = openChunkFile(chunk, /*create=*/false);
  if (!fd_result.ok()) {
    if (fd_result.status().code() == ErrorCode::kNotFound) {
      return Status::success();
    }
    return fd_result.status();
  }
  if (::fdatasync(fd_result.value()) != 0) {
    return Status::ioError(errnoMessage("fdatasync chunk"));
  }
  return Status::success();
}

Result<std::vector<ChunkId>> LocalChunkStore::listChunks() const {
  std::vector<ChunkId> chunks;
  for (size_t shard = 0; shard < kShardCount; ++shard) {
    char name[8];
    std::snprintf(name, sizeof(name), "%02zx", shard);
    const std::string directory = options_.directory + "/shards/" + name;
    DIR* dir = ::opendir(directory.c_str());
    if (dir == nullptr) {
      continue;
    }
    // Each loop owns its DIR handle, so there is no shared state to race on.
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    while (const struct dirent* entry = ::readdir(dir)) {
      const std::string_view filename(entry->d_name);
      if (filename.size() != ChunkId::kSize * 2 + 4 || filename.substr(32) != ".chk") {
        continue;
      }
      auto parsed = ChunkId::fromHex(filename.substr(0, ChunkId::kSize * 2));
      if (parsed.ok()) {
        chunks.push_back(parsed.value());
      }
    }
    ::closedir(dir);
  }
  return chunks;
}

Status LocalChunkStore::verifyChunk(const ChunkId& chunk) {
  auto lock = chunk_locks_.lockShared(ChunkIdHash{}(chunk));
  auto fd_result = openChunkFile(chunk, /*create=*/false);
  LITEFS_RETURN_IF_ERROR(fd_result.status());
  const int fd = fd_result.value();

  ChunkInfo info;
  LITEFS_RETURN_IF_ERROR(readHeader(fd, &info));

  const uint32_t block_size = options_.block_size;
  const uint32_t blocks = (info.length + block_size - 1) / block_size;
  auto& scratch = threadLocalScratch();
  scratch.resize(block_size);
  for (uint32_t block = 0; block < blocks; ++block) {
    bool present = false;
    const Status status =
        loadBlock(fd, block, block_size, scratch.data(), /*verify_checksum=*/true, &present);
    if (!status.ok()) {
      return Status{status.code(), "chunk " + chunk.toHex() + ": " + status.message()};
    }
    if (!present) {
      continue;  // a hole below the chunk length is legal
    }
  }
  return Status::success();
}

}  // namespace litefs::storage
