#include "litefs/kv/wal.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "litefs/common/bytes.h"
#include "litefs/common/crc32c.h"
#include "litefs/common/file_util.h"

namespace litefs::kv {
namespace {

constexpr size_t kFrameHeaderSize = 8;
constexpr uint32_t kMaxRecordSize = 512U * 1024U * 1024U;
constexpr uint8_t kOpPut = 1;
constexpr uint8_t kOpDelete = 2;

}  // namespace

Wal::Wal(std::string path) : path_(std::move(path)) {}

Wal::~Wal() {
  if (fd_ >= 0) {
    ::close(fd_);
  }
}

Status Wal::open(bool truncate) {
  int flags = O_WRONLY | O_CREAT | O_CLOEXEC;
  if (truncate) {
    flags |= O_TRUNC;
  }
  fd_ = ::open(path_.c_str(), flags, 0644);
  if (fd_ < 0) {
    return Status::ioError(errnoMessage(("open " + path_).c_str()));
  }
  const off_t end = ::lseek(fd_, 0, SEEK_END);
  if (end < 0) {
    return Status::ioError(errnoMessage(("lseek " + path_).c_str()));
  }
  size_bytes_ = static_cast<uint64_t>(end);
  return Status::success();
}

Status Wal::close() {
  if (fd_ < 0) {
    return Status::success();
  }
  const int rc = ::close(fd_);
  fd_ = -1;
  if (rc != 0) {
    return Status::ioError(errnoMessage(("close " + path_).c_str()));
  }
  return Status::success();
}

Status Wal::append(std::string_view payload) {
  if (fd_ < 0) {
    return Status::invalidArgument("write-ahead log is not open");
  }
  std::string frame;
  frame.reserve(kFrameHeaderSize + payload.size());
  putFixed32(frame, crc32c(payload));
  putFixed32(frame, static_cast<uint32_t>(payload.size()));
  frame.append(payload);

  LITEFS_RETURN_IF_ERROR(writeFully(fd_, frame.data(), frame.size()));
  size_bytes_ += frame.size();
  return Status::success();
}

Status Wal::truncateTo(uint64_t size) {
  if (fd_ < 0) {
    return Status::invalidArgument("write-ahead log is not open");
  }
  if (::ftruncate(fd_, static_cast<off_t>(size)) != 0) {
    return Status::ioError(errnoMessage(("ftruncate " + path_).c_str()));
  }
  if (::lseek(fd_, static_cast<off_t>(size), SEEK_SET) < 0) {
    return Status::ioError(errnoMessage(("lseek " + path_).c_str()));
  }
  size_bytes_ = size;
  return Status::success();
}

Status Wal::sync() {
  if (fd_ < 0) {
    return Status::invalidArgument("write-ahead log is not open");
  }
  if (::fdatasync(fd_) != 0) {
    return Status::ioError(errnoMessage(("fdatasync " + path_).c_str()));
  }
  return Status::success();
}

Status Wal::replay(const std::string& path,
                   const std::function<Status(uint64_t, std::string_view)>& fn,
                   bool* truncated_tail) {
  if (truncated_tail != nullptr) {
    *truncated_tail = false;
  }
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) {
      return Status::success();
    }
    return Status::ioError(errnoMessage(("open " + path).c_str()));
  }

  std::string buffer;
  buffer.reserve(1U << 20);
  size_t consumed = 0;
  bool eof = false;
  Status result = Status::success();

  while (result.ok()) {
    if (!eof && buffer.size() - consumed < kMaxRecordSize) {
      char chunk[1 << 16];
      const ssize_t n = ::read(fd, chunk, sizeof(chunk));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        result = Status::ioError(errnoMessage(("read " + path).c_str()));
        break;
      }
      if (n == 0) {
        eof = true;
      } else {
        if (consumed > 0) {
          buffer.erase(0, consumed);
          consumed = 0;
        }
        buffer.append(chunk, static_cast<size_t>(n));
      }
    }

    const size_t available = buffer.size() - consumed;
    if (available < kFrameHeaderSize) {
      if (eof) {
        if (available > 0 && truncated_tail != nullptr) {
          *truncated_tail = true;
        }
        break;
      }
      continue;
    }
    const std::string_view frame(buffer.data() + consumed, available);
    const uint32_t expected_crc = getFixed32(frame, 0);
    const uint32_t payload_size = getFixed32(frame, 4);
    if (payload_size > kMaxRecordSize || payload_size < 12) {
      if (truncated_tail != nullptr) {
        *truncated_tail = true;
      }
      break;
    }
    if (available < kFrameHeaderSize + payload_size) {
      if (eof) {
        if (truncated_tail != nullptr) {
          *truncated_tail = true;
        }
        break;
      }
      continue;
    }
    const std::string_view payload = frame.substr(kFrameHeaderSize, payload_size);
    if (crc32c(payload) != expected_crc) {
      if (truncated_tail != nullptr) {
        *truncated_tail = true;
      }
      break;
    }
    const uint64_t version = getFixed64(payload, 0);
    result = fn(version, payload);
    consumed += kFrameHeaderSize + payload_size;
  }

  ::close(fd);
  return result;
}

std::string Wal::encodeBatch(
    uint64_t version, const std::vector<std::pair<std::string, std::optional<std::string>>>& ops) {
  std::string payload;
  putFixed64(payload, version);
  putFixed32(payload, static_cast<uint32_t>(ops.size()));
  for (const auto& [key, value] : ops) {
    payload.push_back(static_cast<char>(value.has_value() ? kOpPut : kOpDelete));
    putFixed32(payload, static_cast<uint32_t>(key.size()));
    payload.append(key);
    const std::string_view data = value.has_value() ? std::string_view(*value) : std::string_view();
    putFixed32(payload, static_cast<uint32_t>(data.size()));
    payload.append(data);
  }
  return payload;
}

}  // namespace litefs::kv
