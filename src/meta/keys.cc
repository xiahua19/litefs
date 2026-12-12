#include "litefs/meta/keys.h"

#include "litefs/common/bytes.h"

namespace litefs::meta {

std::string inodeKey(InodeId id) {
  std::string key;
  key.reserve(kInodePrefix.size() + sizeof(InodeId));
  key.append(kInodePrefix);
  putFixed64(key, id);
  return key;
}

std::string dirEntryKey(InodeId parent, std::string_view name) {
  std::string key;
  key.reserve(kDirEntryPrefix.size() + sizeof(InodeId) + name.size());
  key.append(kDirEntryPrefix);
  putFixed64(key, parent);
  key.append(name);
  return key;
}

std::string dirEntryRangeBegin(InodeId parent) {
  std::string key;
  key.append(kDirEntryPrefix);
  putFixed64(key, parent);
  return key;
}

std::string dirEntryRangeEnd(InodeId parent) {
  std::string key = dirEntryRangeBegin(parent);
  // Lexicographic successor of the prefix: valid for any byte encoding, which
  // matters because ids are stored little endian.
  if (!incrementBytes(key)) {
    key.append(1, '\xff');
  }
  return key;
}

std::string dirEntryCursor(InodeId parent, std::string_view after) {
  std::string key = dirEntryKey(parent, after);
  key.push_back('\0');  // names never contain NUL, so this skips `after`
  return key;
}

std::string encodeDirEntryValue(InodeId ino, FileType type) {
  std::string value;
  value.reserve(sizeof(InodeId) + 1);
  putFixed64(value, ino);
  value.push_back(static_cast<char>(type));
  return value;
}

Result<DirEntry> decodeDirEntry(std::string_view name, std::string_view value) {
  if (value.size() != sizeof(InodeId) + 1) {
    return Status::corruption("directory entry has an unexpected size");
  }
  DirEntry entry;
  entry.name = std::string(name);
  entry.ino = getFixed64(value, 0);
  entry.type = static_cast<FileType>(static_cast<uint8_t>(value[sizeof(InodeId)]));
  return entry;
}

}  // namespace litefs::meta
