// Key layout of the metadata namespace.
//
// Following the 3FS layout, every key is an ASCII table prefix followed by the
// raw encoding of its components:
//
//   INOD | inode id (little endian)                  -> inode record
//   DENT | parent id (little endian) | name          -> {inode id, type}
//   SUPR | "NEXTID"                                  -> inode id allocator
//
// Inode ids are stored little endian so that ids allocated close together land
// on different shards of a distributed key/value store.  Directory entries
// therefore are not ordered by parent id, but the entries of one directory are
// still contiguous and ordered by name, which is what readdir needs.
#pragma once

#include <string>
#include <string_view>

#include "litefs/meta/inode.h"

namespace litefs::meta {

inline constexpr std::string_view kInodePrefix = "INOD";
inline constexpr std::string_view kDirEntryPrefix = "DENT";
inline constexpr std::string_view kSuperPrefix = "SUPR";
inline constexpr std::string_view kNextInodeIdKey = "SUPRNEXTID";

[[nodiscard]] std::string inodeKey(InodeId id);
[[nodiscard]] std::string dirEntryKey(InodeId parent, std::string_view name);

// Inclusive lower bound of the directory entry range of `parent`.
[[nodiscard]] std::string dirEntryRangeBegin(InodeId parent);
// Exclusive upper bound of the directory entry range of `parent`.
[[nodiscard]] std::string dirEntryRangeEnd(InodeId parent);
// Lower bound that skips every entry up to and including `after`.
[[nodiscard]] std::string dirEntryCursor(InodeId parent, std::string_view after);

[[nodiscard]] std::string encodeDirEntryValue(InodeId ino, FileType type);
[[nodiscard]] Result<DirEntry> decodeDirEntry(std::string_view name, std::string_view value);

}  // namespace litefs::meta
