#include "litefs/common/file_util.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace litefs {

std::string errnoMessage(const char* what) {
  // strerror_r keeps the lookup thread safe; the GNU variant returns a pointer
  // that may or may not point into `buffer`.
  char buffer[256];
  const char* text = ::strerror_r(errno, buffer, sizeof(buffer));
  std::string message(what);
  message.append(": ").append(text);
  return message;
}

Status makeDirectories(const std::string& path) {
  if (path.empty()) {
    return Status::invalidArgument("empty directory path");
  }
  std::string partial;
  partial.reserve(path.size());
  size_t position = 0;
  while (position <= path.size()) {
    const size_t slash = path.find('/', position);
    const size_t end = slash == std::string::npos ? path.size() : slash;
    partial.assign(path, 0, end);
    if (!partial.empty()) {
      if (::mkdir(partial.c_str(), 0755) != 0 && errno != EEXIST) {
        return Status::ioError(errnoMessage(("mkdir " + partial).c_str()));
      }
    }
    if (slash == std::string::npos) {
      break;
    }
    position = slash + 1;
  }
  return Status::success();
}

Status syncDirectory(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    return Status::ioError(errnoMessage(("open " + path).c_str()));
  }
  const int rc = ::fsync(fd);
  const int saved = errno;
  ::close(fd);
  if (rc != 0) {
    errno = saved;
    return Status::ioError(errnoMessage(("fsync " + path).c_str()));
  }
  return Status::success();
}

Status readFileToString(const std::string& path, std::string* out) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return Status::ioError(errnoMessage(("open " + path).c_str()));
  }
  out->clear();
  char buffer[65536];
  while (true) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const Status status = Status::ioError(errnoMessage(("read " + path).c_str()));
      ::close(fd);
      return status;
    }
    if (n == 0) {
      break;
    }
    out->append(buffer, static_cast<size_t>(n));
  }
  ::close(fd);
  return Status::success();
}

Status writeFileAtomically(const std::string& path, std::string_view contents) {
  const std::string temporary = path + ".tmp";
  const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Status::ioError(errnoMessage(("open " + temporary).c_str()));
  }
  Status status = writeFully(fd, contents.data(), contents.size());
  if (status.ok() && ::fsync(fd) != 0) {
    status = Status::ioError(errnoMessage(("fsync " + temporary).c_str()));
  }
  ::close(fd);
  if (status.ok() && ::rename(temporary.c_str(), path.c_str()) != 0) {
    status = Status::ioError(errnoMessage(("rename " + temporary).c_str()));
  }
  if (!status.ok()) {
    ::unlink(temporary.c_str());
    return status;
  }
  const size_t slash = path.find_last_of('/');
  if (slash != std::string::npos) {
    return syncDirectory(path.substr(0, slash));
  }
  return Status::success();
}

Status removeFileIfExists(const std::string& path) {
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    return Status::ioError(errnoMessage(("unlink " + path).c_str()));
  }
  return Status::success();
}

bool fileExists(const std::string& path) {
  struct stat info {};
  return ::stat(path.c_str(), &info) == 0;
}

Result<uint64_t> fileSize(const std::string& path) {
  struct stat info {};
  if (::stat(path.c_str(), &info) != 0) {
    return Status::ioError(errnoMessage(("stat " + path).c_str()));
  }
  return static_cast<uint64_t>(info.st_size);
}

Status writeFully(int fd, const void* data, size_t size) {
  const auto* cursor = static_cast<const uint8_t*>(data);
  while (size > 0) {
    const ssize_t n = ::write(fd, cursor, size);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::ioError(errnoMessage("write"));
    }
    cursor += n;
    size -= static_cast<size_t>(n);
  }
  return Status::success();
}

Status pwriteFully(int fd, const void* data, size_t size, uint64_t offset) {
  const auto* cursor = static_cast<const uint8_t*>(data);
  while (size > 0) {
    const ssize_t n = ::pwrite(fd, cursor, size, static_cast<off_t>(offset));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::ioError(errnoMessage("pwrite"));
    }
    cursor += n;
    size -= static_cast<size_t>(n);
    offset += static_cast<uint64_t>(n);
  }
  return Status::success();
}

Status preadFully(int fd, void* data, size_t size, uint64_t offset) {
  auto* cursor = static_cast<uint8_t*>(data);
  while (size > 0) {
    const ssize_t n = ::pread(fd, cursor, size, static_cast<off_t>(offset));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::ioError(errnoMessage("pread"));
    }
    if (n == 0) {
      return Status::corruption("unexpected end of file");
    }
    cursor += n;
    size -= static_cast<size_t>(n);
    offset += static_cast<uint64_t>(n);
  }
  return Status::success();
}

Status pwritevFully(int fd, const struct iovec* iov, int count, uint64_t offset) {
  struct iovec pending[16];
  if (count <= 0 || count > 16) {
    return Status::invalidArgument("iovec count out of range");
  }
  size_t total = 0;
  for (int i = 0; i < count; ++i) {
    pending[i] = iov[i];
    total += iov[i].iov_len;
  }

  int first = 0;
  while (total > 0) {
    const ssize_t n = ::pwritev(fd, pending + first, count - first, static_cast<off_t>(offset));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::ioError(errnoMessage("pwritev"));
    }
    if (n == 0) {
      return Status::ioError("pwritev wrote no bytes");
    }
    auto written = static_cast<size_t>(n);
    offset += written;
    total -= written;
    while (first < count && written >= pending[first].iov_len) {
      written -= pending[first].iov_len;
      ++first;
    }
    if (first < count && written > 0) {
      pending[first].iov_base = static_cast<uint8_t*>(pending[first].iov_base) + written;
      pending[first].iov_len -= written;
    }
  }
  return Status::success();
}

}  // namespace litefs
