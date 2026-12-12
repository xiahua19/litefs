// Inode model and its binary encoding.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "litefs/common/status.h"

namespace litefs::meta {

using InodeId = uint64_t;

inline constexpr InodeId kInvalidInodeId = 0;
inline constexpr InodeId kRootInodeId = 1;
inline constexpr size_t kMaxNameLength = 255;

enum class FileType : uint8_t {
  kRegular = 1,
  kDirectory = 2,
  kSymlink = 3,
  kCharDevice = 4,
  kBlockDevice = 5,
  kFifo = 6,
  kSocket = 7,
};

enum InodeFlags : uint32_t {
  kInodeFlagNone = 0,
  // Set when the last link is gone but the inode is still referenced by an
  // open handle; the record (and its chunks) are reclaimed once the last
  // handle is released or at the next mount.
  kInodeFlagOrphan = 1U << 0,
};

struct Inode {
  InodeId id{kInvalidInodeId};
  FileType type{FileType::kRegular};
  uint32_t mode{0};
  uint32_t uid{0};
  uint32_t gid{0};
  uint32_t nlink{1};
  uint32_t rdev{0};
  uint32_t flags{kInodeFlagNone};
  uint64_t size{0};
  // Bumped by every truncate so that a stale in-flight write cannot resurrect
  // an old file length.
  uint64_t truncate_ver{0};
  int64_t atime_ns{0};
  int64_t mtime_ns{0};
  int64_t ctime_ns{0};
  // Parent directory, maintained for directories only (rename loop detection).
  InodeId parent{kInvalidInodeId};
  std::string symlink_target;

  [[nodiscard]] bool isDirectory() const noexcept { return type == FileType::kDirectory; }
  [[nodiscard]] bool isSymlink() const noexcept { return type == FileType::kSymlink; }
  [[nodiscard]] bool isOrphan() const noexcept { return (flags & kInodeFlagOrphan) != 0; }

  [[nodiscard]] std::string encode() const;
  static Result<Inode> decode(std::string_view data);
};

struct DirEntry {
  std::string name;
  InodeId ino{kInvalidInodeId};
  FileType type{FileType::kRegular};
};

// Partial inode update.  Unset fields are left untouched.
struct SetAttr {
  std::optional<uint32_t> mode;
  std::optional<uint32_t> uid;
  std::optional<uint32_t> gid;
  std::optional<uint64_t> size;
  std::optional<int64_t> atime_ns;
  std::optional<int64_t> mtime_ns;
};

[[nodiscard]] int64_t currentTimeNanos() noexcept;
[[nodiscard]] Status validateName(std::string_view name);

}  // namespace litefs::meta
