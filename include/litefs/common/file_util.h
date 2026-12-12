// Thin POSIX helpers shared by the storage engine and the WAL.
#pragma once

#include <sys/uio.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "litefs/common/bytes.h"
#include "litefs/common/status.h"

namespace litefs {

// Formats errno into a Status message, e.g. "pread failed: Input/output error".
// Thread safe: reads errno from the calling thread only.
std::string errnoMessage(const char* what);

Status makeDirectories(const std::string& path);
Status syncDirectory(const std::string& path);
Status readFileToString(const std::string& path, std::string* out);
Status writeFileAtomically(const std::string& path, std::string_view contents);
Status removeFileIfExists(const std::string& path);
[[nodiscard]] bool fileExists(const std::string& path);
[[nodiscard]] Result<uint64_t> fileSize(const std::string& path);

// Loops until the whole buffer has been transferred.
Status writeFully(int fd, const void* data, size_t size);
Status pwriteFully(int fd, const void* data, size_t size, uint64_t offset);
Status preadFully(int fd, void* data, size_t size, uint64_t offset);

// Scatter-gather variants; `count` must not exceed IOV_MAX.
Status pwritevFully(int fd, const struct iovec* iov, int count, uint64_t offset);

}  // namespace litefs
