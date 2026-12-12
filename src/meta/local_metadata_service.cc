#include "litefs/meta/local_metadata_service.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

#include "litefs/common/bytes.h"
#include "litefs/common/log.h"
#include "litefs/meta/keys.h"

namespace litefs::meta {
namespace {

constexpr int kMaxTransactionRetries = 12;
constexpr size_t kMaxDirectoryDepth = 4096;

void backoff(int attempt) {
  const auto delay = std::chrono::microseconds(50 << std::min(attempt, 6));
  std::this_thread::sleep_for(delay);
}

}  // namespace

LocalMetadataService::LocalMetadataService(kv::Store& store, InodeId first_inode_id)
    : store_(store), allocator_(store, first_inode_id) {}

Status LocalMetadataService::runTransaction(bool read_only,
                                            const std::function<Status(kv::Transaction&)>& body) {
  for (int attempt = 0; attempt <= kMaxTransactionRetries; ++attempt) {
    auto txn_result = store_.begin(read_only);
    if (!txn_result.ok()) {
      return txn_result.status();
    }
    auto txn = std::move(txn_result).value();

    Status status = body(*txn);
    if (status.ok()) {
      status = txn->commit();
    }
    if (status.code() != ErrorCode::kConflict) {
      return status;
    }
    if (attempt == kMaxTransactionRetries) {
      break;
    }
    backoff(attempt);
  }
  return Status::conflict("metadata transaction kept conflicting");
}

Result<Inode> LocalMetadataService::loadInode(kv::Transaction& txn, InodeId id) {
  auto stored = txn.get(inodeKey(id));
  if (!stored.ok()) {
    return stored.status();
  }
  if (!stored.value().has_value()) {
    return Status::notFound("inode " + std::to_string(id) + " does not exist");
  }
  auto decoded = Inode::decode(*stored.value());
  if (!decoded.ok()) {
    return decoded.status();
  }
  Inode inode = std::move(decoded).value();
  inode.id = id;
  return inode;
}

Result<Inode> LocalMetadataService::requireInode(kv::Transaction& txn, InodeId id) {
  return loadInode(txn, id);
}

Status LocalMetadataService::storeInode(kv::Transaction& txn, const Inode& inode) {
  return txn.put(inodeKey(inode.id), inode.encode());
}

Result<std::optional<DirEntry>> LocalMetadataService::findDirEntry(kv::Transaction& txn,
                                                                   InodeId parent,
                                                                   std::string_view name) {
  auto stored = txn.get(dirEntryKey(parent, name));
  if (!stored.ok()) {
    return stored.status();
  }
  if (!stored.value().has_value()) {
    return std::optional<DirEntry>();
  }
  auto decoded = decodeDirEntry(name, *stored.value());
  if (!decoded.ok()) {
    return decoded.status();
  }
  return std::optional<DirEntry>(std::move(decoded).value());
}

Result<DirEntry> LocalMetadataService::requireDirEntry(kv::Transaction& txn, InodeId parent,
                                                       std::string_view name) {
  auto found = findDirEntry(txn, parent, name);
  if (!found.ok()) {
    return found.status();
  }
  if (!found.value().has_value()) {
    return Status::notFound("entry '" + std::string(name) + "' does not exist");
  }
  return std::move(found).value().value();
}

Status LocalMetadataService::removeDirEntry(kv::Transaction& txn, InodeId parent,
                                            std::string_view name) {
  return txn.del(dirEntryKey(parent, name));
}

Status LocalMetadataService::format() {
  return runTransaction(/*read_only=*/false, [](kv::Transaction& txn) -> Status {
    auto existing = txn.snapshotGet(inodeKey(kRootInodeId));
    if (!existing.ok()) {
      return existing.status();
    }
    if (existing.value().has_value()) {
      return Status::alreadyExists("namespace is already formatted");
    }

    const int64_t now = currentTimeNanos();
    Inode root;
    root.id = kRootInodeId;
    root.type = FileType::kDirectory;
    root.mode = 0755;
    root.nlink = 2;
    root.parent = kRootInodeId;
    root.atime_ns = now;
    root.mtime_ns = now;
    root.ctime_ns = now;
    LITEFS_RETURN_IF_ERROR(storeInode(txn, root));

    std::string next;
    putFixed64(next, kRootInodeId + 1);
    return txn.put(kNextInodeIdKey, next);
  });
}

Result<Inode> LocalMetadataService::getattr(InodeId id) {
  Inode inode;
  const Status status = runTransaction(/*read_only=*/true, [&](kv::Transaction& txn) -> Status {
    auto loaded = loadInode(txn, id);
    if (!loaded.ok()) {
      return loaded.status();
    }
    inode = std::move(loaded).value();
    return Status::success();
  });
  if (!status.ok()) {
    return status;
  }
  return inode;
}

Result<InodeId> LocalMetadataService::lookup(InodeId parent, std::string_view name) {
  LITEFS_RETURN_IF_ERROR(validateName(name));
  InodeId result = kInvalidInodeId;
  const Status status = runTransaction(/*read_only=*/true, [&](kv::Transaction& txn) -> Status {
    auto parent_inode = loadInode(txn, parent);
    if (!parent_inode.ok()) {
      return parent_inode.status();
    }
    if (!parent_inode.value().isDirectory()) {
      return Status::notDirectory("parent inode is not a directory");
    }
    auto entry = findDirEntry(txn, parent, name);
    if (!entry.ok()) {
      return entry.status();
    }
    if (!entry.value().has_value()) {
      return Status::notFound("entry '" + std::string(name) + "' does not exist");
    }
    result = entry.value()->ino;
    return Status::success();
  });
  if (!status.ok()) {
    return status;
  }
  return result;
}

Result<std::vector<DirEntry>> LocalMetadataService::readdir(InodeId parent, std::string_view after,
                                                            size_t limit) {
  std::vector<DirEntry> entries;
  const Status status = runTransaction(/*read_only=*/true, [&](kv::Transaction& txn) -> Status {
    entries.clear();
    auto parent_inode = loadInode(txn, parent);
    if (!parent_inode.ok()) {
      return parent_inode.status();
    }
    if (!parent_inode.value().isDirectory()) {
      return Status::notDirectory("inode is not a directory");
    }

    const std::string begin =
        after.empty() ? dirEntryRangeBegin(parent) : dirEntryCursor(parent, after);
    auto scanned = txn.scan(begin, dirEntryRangeEnd(parent), limit, /*snapshot=*/true);
    if (!scanned.ok()) {
      return scanned.status();
    }
    const std::string prefix = dirEntryRangeBegin(parent);
    for (const auto& item : scanned.value()) {
      if (item.key.size() <= prefix.size()) {
        return Status::corruption("directory entry key is malformed");
      }
      auto decoded = decodeDirEntry(std::string_view(item.key).substr(prefix.size()), item.value);
      if (!decoded.ok()) {
        return decoded.status();
      }
      entries.push_back(std::move(decoded).value());
    }
    return Status::success();
  });
  if (!status.ok()) {
    return status;
  }
  return entries;
}

Result<Inode> LocalMetadataService::createInDirectory(InodeId parent, std::string_view name,
                                                      const Inode& attributes) {
  LITEFS_RETURN_IF_ERROR(validateName(name));
  if (attributes.type != FileType::kRegular && attributes.type != FileType::kDirectory &&
      attributes.type != FileType::kSymlink) {
    return Status::invalidArgument("unsupported inode type for create");
  }
  const bool directory = attributes.type == FileType::kDirectory;

  Inode created;
  const Status status = runTransaction(/*read_only=*/false, [&](kv::Transaction& txn) -> Status {
    auto parent_result = requireInode(txn, parent);
    if (!parent_result.ok()) {
      return parent_result.status();
    }
    Inode parent_inode = std::move(parent_result).value();
    if (!parent_inode.isDirectory()) {
      return Status::notDirectory("parent inode is not a directory");
    }

    auto existing = findDirEntry(txn, parent, name);
    if (!existing.ok()) {
      return existing.status();
    }
    if (existing.value().has_value()) {
      return Status::alreadyExists("entry '" + std::string(name) + "' already exists");
    }

    auto id_result = allocator_.allocate();
    if (!id_result.ok()) {
      return id_result.status();
    }

    const int64_t now = currentTimeNanos();
    Inode inode = attributes;
    inode.id = id_result.value();
    inode.nlink = directory ? 2 : 1;
    inode.flags = kInodeFlagNone;
    inode.truncate_ver = 0;
    inode.parent = directory ? parent : kInvalidInodeId;
    inode.size = inode.type == FileType::kSymlink ? inode.symlink_target.size() : 0;
    inode.atime_ns = now;
    inode.mtime_ns = now;
    inode.ctime_ns = now;

    LITEFS_RETURN_IF_ERROR(storeInode(txn, inode));
    LITEFS_RETURN_IF_ERROR(
        txn.put(dirEntryKey(parent, name), encodeDirEntryValue(inode.id, inode.type)));

    parent_inode.mtime_ns = now;
    parent_inode.ctime_ns = now;
    if (directory) {
      parent_inode.nlink += 1;
    }
    LITEFS_RETURN_IF_ERROR(storeInode(txn, parent_inode));

    created = std::move(inode);
    return Status::success();
  });
  if (!status.ok()) {
    return status;
  }
  return created;
}

Result<Inode> LocalMetadataService::create(InodeId parent, std::string_view name,
                                           const Inode& attributes) {
  return createInDirectory(parent, name, attributes);
}

Result<Inode> LocalMetadataService::link(InodeId target, InodeId new_parent,
                                         std::string_view new_name) {
  LITEFS_RETURN_IF_ERROR(validateName(new_name));

  Inode linked;
  const Status status = runTransaction(/*read_only=*/false, [&](kv::Transaction& txn) -> Status {
    auto target_result = requireInode(txn, target);
    if (!target_result.ok()) {
      return target_result.status();
    }
    Inode target_inode = std::move(target_result).value();
    if (target_inode.isDirectory()) {
      return Status{ErrorCode::kPermissionDenied, "hard links to directories are not allowed"};
    }

    auto parent_result = requireInode(txn, new_parent);
    if (!parent_result.ok()) {
      return parent_result.status();
    }
    Inode parent_inode = std::move(parent_result).value();
    if (!parent_inode.isDirectory()) {
      return Status::notDirectory("parent inode is not a directory");
    }

    auto existing = findDirEntry(txn, new_parent, new_name);
    if (!existing.ok()) {
      return existing.status();
    }
    if (existing.value().has_value()) {
      return Status::alreadyExists("entry '" + std::string(new_name) + "' already exists");
    }

    const int64_t now = currentTimeNanos();
    LITEFS_RETURN_IF_ERROR(txn.put(dirEntryKey(new_parent, new_name),
                                   encodeDirEntryValue(target_inode.id, target_inode.type)));

    target_inode.nlink += 1;
    target_inode.ctime_ns = now;
    LITEFS_RETURN_IF_ERROR(storeInode(txn, target_inode));

    parent_inode.mtime_ns = now;
    parent_inode.ctime_ns = now;
    LITEFS_RETURN_IF_ERROR(storeInode(txn, parent_inode));

    linked = std::move(target_inode);
    return Status::success();
  });
  if (!status.ok()) {
    return status;
  }
  return linked;
}

Status LocalMetadataService::removeEntry(InodeId parent, std::string_view name, bool directory) {
  LITEFS_RETURN_IF_ERROR(validateName(name));

  return runTransaction(/*read_only=*/false, [&](kv::Transaction& txn) -> Status {
    auto parent_result = requireInode(txn, parent);
    if (!parent_result.ok()) {
      return parent_result.status();
    }
    Inode parent_inode = std::move(parent_result).value();
    if (!parent_inode.isDirectory()) {
      return Status::notDirectory("parent inode is not a directory");
    }

    auto entry = requireDirEntry(txn, parent, name);
    if (!entry.ok()) {
      return entry.status();
    }

    auto child_result = requireInode(txn, entry.value().ino);
    if (!child_result.ok()) {
      return child_result.status();
    }
    Inode child = std::move(child_result).value();

    if (directory && !child.isDirectory()) {
      return Status::notDirectory("entry is not a directory");
    }
    if (!directory && child.isDirectory()) {
      return Status::isDirectory("entry is a directory");
    }

    const int64_t now = currentTimeNanos();
    if (child.isDirectory()) {
      auto remaining = txn.scan(dirEntryRangeBegin(child.id), dirEntryRangeEnd(child.id), 1,
                                /*snapshot=*/false);
      if (!remaining.ok()) {
        return remaining.status();
      }
      if (!remaining.value().empty()) {
        return Status::notEmpty("directory '" + std::string(name) + "' is not empty");
      }
      parent_inode.nlink -= 1;
      // A directory owns no data and cannot be held open by a file handle, so
      // its record goes away with its last entry.
      LITEFS_RETURN_IF_ERROR(removeDirEntry(txn, parent, name));
      LITEFS_RETURN_IF_ERROR(txn.del(inodeKey(child.id)));
      parent_inode.mtime_ns = now;
      parent_inode.ctime_ns = now;
      return storeInode(txn, parent_inode);
    }

    child.nlink -= 1;
    if (child.nlink == 0) {
      // Keep the record: an open handle may still reference it.  The caller
      // reclaims it once the last handle is gone (or at the next mount).
      child.flags |= kInodeFlagOrphan;
    }
    child.ctime_ns = now;
    LITEFS_RETURN_IF_ERROR(storeInode(txn, child));
    LITEFS_RETURN_IF_ERROR(removeDirEntry(txn, parent, name));

    parent_inode.mtime_ns = now;
    parent_inode.ctime_ns = now;
    return storeInode(txn, parent_inode);
  });
}

Status LocalMetadataService::unlink(InodeId parent, std::string_view name) {
  return removeEntry(parent, name, /*directory=*/false);
}

Status LocalMetadataService::rmdir(InodeId parent, std::string_view name) {
  return removeEntry(parent, name, /*directory=*/true);
}

Status LocalMetadataService::rename(InodeId old_parent, std::string_view old_name,
                                    InodeId new_parent, std::string_view new_name, uint32_t flags) {
  LITEFS_RETURN_IF_ERROR(validateName(old_name));
  LITEFS_RETURN_IF_ERROR(validateName(new_name));
  if ((flags & kRenameExchange) != 0U && (flags & kRenameNoReplace) != 0U) {
    return Status::invalidArgument("conflicting rename flags");
  }

  return runTransaction(/*read_only=*/false, [&](kv::Transaction& txn) -> Status {
    auto old_parent_result = requireInode(txn, old_parent);
    if (!old_parent_result.ok()) {
      return old_parent_result.status();
    }
    Inode old_parent_inode = std::move(old_parent_result).value();
    if (!old_parent_inode.isDirectory()) {
      return Status::notDirectory("source parent is not a directory");
    }

    auto new_parent_result = requireInode(txn, new_parent);
    if (!new_parent_result.ok()) {
      return new_parent_result.status();
    }
    Inode new_parent_inode = std::move(new_parent_result).value();
    if (!new_parent_inode.isDirectory()) {
      return Status::notDirectory("destination parent is not a directory");
    }

    auto source_entry = requireDirEntry(txn, old_parent, old_name);
    if (!source_entry.ok()) {
      return source_entry.status();
    }
    auto source_result = requireInode(txn, source_entry.value().ino);
    if (!source_result.ok()) {
      return source_result.status();
    }
    Inode source = std::move(source_result).value();

    auto destination_entry = findDirEntry(txn, new_parent, new_name);
    if (!destination_entry.ok()) {
      return destination_entry.status();
    }
    const bool destination_exists = destination_entry.value().has_value();

    const int64_t now = currentTimeNanos();
    const std::string source_value = encodeDirEntryValue(source.id, source.type);

    if ((flags & kRenameExchange) != 0U) {
      if (!destination_exists) {
        return Status::notFound("exchange destination does not exist");
      }
      auto destination_result = requireInode(txn, destination_entry.value()->ino);
      if (!destination_result.ok()) {
        return destination_result.status();
      }
      Inode destination = std::move(destination_result).value();

      LITEFS_RETURN_IF_ERROR(txn.put(dirEntryKey(old_parent, old_name),
                                     encodeDirEntryValue(destination.id, destination.type)));
      LITEFS_RETURN_IF_ERROR(txn.put(dirEntryKey(new_parent, new_name), source_value));

      if (source.isDirectory()) {
        source.parent = new_parent;
      }
      if (destination.isDirectory()) {
        destination.parent = old_parent;
      }
      source.ctime_ns = now;
      destination.ctime_ns = now;
      LITEFS_RETURN_IF_ERROR(storeInode(txn, source));
      LITEFS_RETURN_IF_ERROR(storeInode(txn, destination));

      old_parent_inode.mtime_ns = now;
      old_parent_inode.ctime_ns = now;
      new_parent_inode.mtime_ns = now;
      new_parent_inode.ctime_ns = now;
      LITEFS_RETURN_IF_ERROR(storeInode(txn, old_parent_inode));
      return storeInode(txn, new_parent_inode);
    }

    if (destination_exists) {
      if ((flags & kRenameNoReplace) != 0U) {
        return Status::alreadyExists("destination already exists");
      }
      auto destination_result = requireInode(txn, destination_entry.value()->ino);
      if (!destination_result.ok()) {
        return destination_result.status();
      }
      Inode destination = std::move(destination_result).value();

      if (destination.isDirectory()) {
        if (!source.isDirectory()) {
          return Status::notDirectory("cannot replace a directory with a non-directory");
        }
        auto remaining = txn.scan(dirEntryRangeBegin(destination.id),
                                  dirEntryRangeEnd(destination.id), 1, /*snapshot=*/false);
        if (!remaining.ok()) {
          return remaining.status();
        }
        if (!remaining.value().empty()) {
          return Status::notEmpty("destination directory is not empty");
        }
        new_parent_inode.nlink -= 1;
        // An empty directory cannot be held open by a file handle: drop it.
        LITEFS_RETURN_IF_ERROR(txn.del(inodeKey(destination.id)));
      } else {
        if (source.isDirectory()) {
          return Status::notDirectory("cannot replace a non-directory with a directory");
        }
        destination.nlink -= 1;
        if (destination.nlink == 0) {
          destination.flags |= kInodeFlagOrphan;
        }
        destination.ctime_ns = now;
        LITEFS_RETURN_IF_ERROR(storeInode(txn, destination));
      }
      LITEFS_RETURN_IF_ERROR(removeDirEntry(txn, new_parent, new_name));
    }

    if (source.isDirectory() && old_parent != new_parent) {
      // Reject moves that would make a directory its own ancestor.
      InodeId cursor = new_parent;
      for (size_t depth = 0; depth < kMaxDirectoryDepth && cursor != kRootInodeId; ++depth) {
        if (cursor == source.id) {
          return Status{ErrorCode::kLoop, "rename would create a directory loop"};
        }
        auto ancestor = loadInode(txn, cursor);
        if (!ancestor.ok()) {
          return ancestor.status();
        }
        if (ancestor.value().parent == cursor) {
          break;
        }
        cursor = ancestor.value().parent;
      }
    }

    if (old_parent != new_parent || old_name != new_name) {
      LITEFS_RETURN_IF_ERROR(txn.put(dirEntryKey(new_parent, new_name), source_value));
      LITEFS_RETURN_IF_ERROR(removeDirEntry(txn, old_parent, old_name));
    }

    if (source.isDirectory()) {
      source.parent = new_parent;
      if (old_parent != new_parent) {
        old_parent_inode.nlink -= 1;
        new_parent_inode.nlink += 1;
      }
    }
    source.ctime_ns = now;
    LITEFS_RETURN_IF_ERROR(storeInode(txn, source));

    old_parent_inode.mtime_ns = now;
    old_parent_inode.ctime_ns = now;
    new_parent_inode.mtime_ns = now;
    new_parent_inode.ctime_ns = now;
    LITEFS_RETURN_IF_ERROR(storeInode(txn, old_parent_inode));
    return storeInode(txn, new_parent_inode);
  });
}

Status LocalMetadataService::setattr(InodeId id, const SetAttr& attributes) {
  return runTransaction(/*read_only=*/false, [&](kv::Transaction& txn) -> Status {
    auto loaded = requireInode(txn, id);
    if (!loaded.ok()) {
      return loaded.status();
    }
    Inode inode = std::move(loaded).value();

    if (attributes.mode.has_value()) {
      inode.mode = *attributes.mode & 07777U;
    }
    if (attributes.uid.has_value()) {
      inode.uid = *attributes.uid;
    }
    if (attributes.gid.has_value()) {
      inode.gid = *attributes.gid;
    }
    if (attributes.size.has_value() && *attributes.size != inode.size) {
      inode.size = *attributes.size;
      inode.truncate_ver += 1;
    }
    if (attributes.atime_ns.has_value()) {
      inode.atime_ns = *attributes.atime_ns;
    }
    if (attributes.mtime_ns.has_value()) {
      inode.mtime_ns = *attributes.mtime_ns;
    }
    inode.ctime_ns = currentTimeNanos();
    return storeInode(txn, inode);
  });
}

Status LocalMetadataService::extendSize(InodeId id, uint64_t size) {
  return runTransaction(/*read_only=*/false, [&](kv::Transaction& txn) -> Status {
    auto loaded = requireInode(txn, id);
    if (!loaded.ok()) {
      return loaded.status();
    }
    Inode inode = std::move(loaded).value();
    if (inode.type != FileType::kRegular) {
      return Status::invalidArgument("only regular files have a size");
    }
    if (size <= inode.size) {
      return Status::success();
    }
    const int64_t now = currentTimeNanos();
    inode.size = size;
    inode.mtime_ns = now;
    inode.ctime_ns = now;
    return storeInode(txn, inode);
  });
}

Result<std::vector<InodeId>> LocalMetadataService::listOrphans() {
  std::vector<InodeId> orphans;
  const Status status = runTransaction(/*read_only=*/true, [&](kv::Transaction& txn) -> Status {
    orphans.clear();
    std::string begin(kInodePrefix);
    std::string end(kInodePrefix);
    if (!incrementBytes(end)) {
      end.append(1, '\xff');
    }
    auto scanned = txn.scan(begin, end, /*limit=*/0, /*snapshot=*/true);
    if (!scanned.ok()) {
      return scanned.status();
    }
    for (const auto& item : scanned.value()) {
      auto decoded = Inode::decode(item.value);
      if (!decoded.ok()) {
        return decoded.status();
      }
      if (decoded.value().isOrphan()) {
        orphans.push_back(getFixed64(item.key, kInodePrefix.size()));
      }
    }
    return Status::success();
  });
  if (!status.ok()) {
    return status;
  }
  return orphans;
}

Status LocalMetadataService::removeInode(InodeId id) {
  return runTransaction(/*read_only=*/false, [&](kv::Transaction& txn) -> Status {
    auto loaded = requireInode(txn, id);
    if (!loaded.ok()) {
      return loaded.status();
    }
    if (loaded.value().nlink != 0) {
      return Status{ErrorCode::kBusy, "inode still has links"};
    }
    return txn.del(inodeKey(id));
  });
}

Result<InodeId> LocalMetadataService::allocateInodeId() {
  return allocator_.allocate();
}

Status LocalMetadataService::sync() {
  return store_.sync();
}

}  // namespace litefs::meta
