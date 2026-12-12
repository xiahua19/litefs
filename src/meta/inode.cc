#include "litefs/meta/inode.h"

#include <ctime>

#include "litefs/common/bytes.h"

namespace litefs::meta {
namespace {

constexpr size_t kFixedSize = 88;

}  // namespace

int64_t currentTimeNanos() noexcept {
  struct timespec now {};
  ::clock_gettime(CLOCK_REALTIME, &now);
  return static_cast<int64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

Status validateName(std::string_view name) {
  if (name.empty()) {
    return Status::invalidArgument("name is empty");
  }
  if (name.size() > kMaxNameLength) {
    return Status{ErrorCode::kNameTooLong, "name is longer than 255 bytes"};
  }
  if (name == "." || name == "..") {
    return Status::invalidArgument("name is reserved");
  }
  for (const char character : name) {
    if (character == '/' || character == '\0') {
      return Status::invalidArgument("name contains a forbidden character");
    }
  }
  return Status::success();
}

std::string Inode::encode() const {
  std::string out;
  out.reserve(kFixedSize + symlink_target.size());
  putFixed64(out, id);
  out.push_back(static_cast<char>(type));
  out.append(3, '\0');  // reserved, keeps the following fields aligned
  putFixed32(out, mode);
  putFixed32(out, uid);
  putFixed32(out, gid);
  putFixed32(out, nlink);
  putFixed32(out, rdev);
  putFixed32(out, flags);
  putFixed64(out, size);
  putFixed64(out, truncate_ver);
  putFixed64(out, static_cast<uint64_t>(atime_ns));
  putFixed64(out, static_cast<uint64_t>(mtime_ns));
  putFixed64(out, static_cast<uint64_t>(ctime_ns));
  putFixed64(out, parent);
  putFixed32(out, static_cast<uint32_t>(symlink_target.size()));
  out.append(symlink_target);
  return out;
}

Result<Inode> Inode::decode(std::string_view data) {
  if (data.size() < kFixedSize) {
    return Status::corruption("inode record is truncated");
  }
  Inode inode;
  inode.id = getFixed64(data, 0);
  const uint8_t type = static_cast<uint8_t>(data[8]);
  if (type < static_cast<uint8_t>(FileType::kRegular) ||
      type > static_cast<uint8_t>(FileType::kSocket)) {
    return Status::corruption("inode record has an unknown type");
  }
  inode.type = static_cast<FileType>(type);
  inode.mode = getFixed32(data, 12);
  inode.uid = getFixed32(data, 16);
  inode.gid = getFixed32(data, 20);
  inode.nlink = getFixed32(data, 24);
  inode.rdev = getFixed32(data, 28);
  inode.flags = getFixed32(data, 32);
  inode.size = getFixed64(data, 36);
  inode.truncate_ver = getFixed64(data, 44);
  inode.atime_ns = static_cast<int64_t>(getFixed64(data, 52));
  inode.mtime_ns = static_cast<int64_t>(getFixed64(data, 60));
  inode.ctime_ns = static_cast<int64_t>(getFixed64(data, 68));
  inode.parent = getFixed64(data, 76);
  const uint32_t target_size = getFixed32(data, 84);
  if (data.size() != kFixedSize + target_size) {
    return Status::corruption("inode record has an unexpected size");
  }
  inode.symlink_target.assign(data.substr(kFixedSize, target_size));
  return inode;
}

}  // namespace litefs::meta
