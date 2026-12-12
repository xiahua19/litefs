// Tests for the metadata namespace: inodes, directory entries, links, renames
// and the orphan protocol.

#include <memory>
#include <string>
#include <vector>

#include "litefs/kv/mvcc_store.h"
#include "litefs/meta/local_metadata_service.h"
#include "test_framework.h"

namespace {

using litefs::ErrorCode;
using litefs::Status;
using litefs::kv::MvccStore;
using litefs::kv::MvccStoreOptions;
using litefs::meta::DirEntry;
using litefs::meta::FileType;
using litefs::meta::Inode;
using litefs::meta::InodeId;
using litefs::meta::LocalMetadataService;
using litefs::meta::SetAttr;
using litefs::testing::TempDir;

struct Fixture {
  TempDir temp_dir;
  std::unique_ptr<MvccStore> store;
  std::unique_ptr<LocalMetadataService> metadata;

  Fixture() {
    MvccStoreOptions options;
    options.directory = temp_dir.sub("meta");
    options.sync_on_commit = false;
    store = std::make_unique<MvccStore>(options);
    const Status status = store->open();
    if (!status.ok()) {
      litefs::testing::reportFailure(__FILE__, __LINE__, status.toString());
      return;
    }
    metadata = std::make_unique<LocalMetadataService>(*store);
    const Status formatted = metadata->format();
    if (!formatted.ok()) {
      litefs::testing::reportFailure(__FILE__, __LINE__, formatted.toString());
    }
  }

  static Inode file(uint32_t mode = 0644) {
    Inode attributes;
    attributes.type = FileType::kRegular;
    attributes.mode = mode;
    attributes.uid = 1000;
    attributes.gid = 1000;
    return attributes;
  }

  static Inode directory(uint32_t mode = 0755) {
    Inode attributes;
    attributes.type = FileType::kDirectory;
    attributes.mode = mode;
    return attributes;
  }

  static Inode symlink(const std::string& target) {
    Inode attributes;
    attributes.type = FileType::kSymlink;
    attributes.mode = 0777;
    attributes.symlink_target = target;
    return attributes;
  }

  static std::vector<std::string> names(const std::vector<DirEntry>& entries) {
    std::vector<std::string> result;
    result.reserve(entries.size());
    for (const DirEntry& entry : entries) {
      result.push_back(entry.name);
    }
    return result;
  }
};

}  // namespace

LITEFS_TEST(metadata_format_creates_the_root) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);

  auto root = fixture.metadata->getattr(litefs::meta::kRootInodeId);
  REQUIRE(root.ok());
  CHECK(root.value().isDirectory());
  CHECK(root.value().nlink == 2);
  CHECK(fixture.metadata->format().code() == ErrorCode::kAlreadyExists);

  auto missing = fixture.metadata->getattr(12345);
  CHECK(missing.status().code() == ErrorCode::kNotFound);
}

LITEFS_TEST(metadata_create_lookup_and_readdir) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto created = fixture.metadata->create(root, "beta", Fixture::file());
  REQUIRE(created.ok());
  CHECK(created.value().type == FileType::kRegular);
  CHECK(created.value().nlink == 1);
  CHECK(created.value().size == 0);
  REQUIRE_OK(fixture.metadata->create(root, "alpha", Fixture::file()));
  REQUIRE_OK(fixture.metadata->create(root, "gamma", Fixture::file()));

  auto duplicate = fixture.metadata->create(root, "alpha", Fixture::file());
  CHECK(duplicate.status().code() == ErrorCode::kAlreadyExists);

  auto ino = fixture.metadata->lookup(root, "beta");
  REQUIRE(ino.ok());
  CHECK(ino.value() == created.value().id);

  auto missing = fixture.metadata->lookup(root, "delta");
  CHECK(missing.status().code() == ErrorCode::kNotFound);

  auto entries = fixture.metadata->readdir(root, "", 0);
  REQUIRE(entries.ok());
  const std::vector<std::string> expected = {"alpha", "beta", "gamma"};
  CHECK(Fixture::names(entries.value()) == expected);

  // Pagination follows the same order.
  auto page = fixture.metadata->readdir(root, "", 2);
  REQUIRE(page.ok());
  REQUIRE(page.value().size() == 2);
  CHECK(page.value()[0].name == "alpha");
  auto next = fixture.metadata->readdir(root, page.value().back().name, 2);
  REQUIRE(next.ok());
  REQUIRE(next.value().size() == 1);
  CHECK(next.value()[0].name == "gamma");
}

LITEFS_TEST(metadata_rejects_invalid_names) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  CHECK(!fixture.metadata->create(root, "", Fixture::file()).ok());
  CHECK(!fixture.metadata->create(root, "a/b", Fixture::file()).ok());
  CHECK(!fixture.metadata->create(root, ".", Fixture::file()).ok());
  CHECK(!fixture.metadata->create(root, "..", Fixture::file()).ok());
  CHECK(!fixture.metadata->create(root, std::string(300, 'x'), Fixture::file()).ok());
  CHECK(!fixture.metadata->create(root, std::string("nul\0byte", 8), Fixture::file()).ok());

  Inode fifo = Fixture::file();
  fifo.type = FileType::kFifo;
  CHECK(fixture.metadata->create(root, "fifo", fifo).status().code() ==
        ErrorCode::kInvalidArgument);
}

LITEFS_TEST(metadata_unlink_marks_the_inode_orphaned) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto created = fixture.metadata->create(root, "file", Fixture::file());
  REQUIRE(created.ok());
  const InodeId id = created.value().id;

  REQUIRE_OK(fixture.metadata->unlink(root, "file"));
  CHECK(fixture.metadata->lookup(root, "file").status().code() == ErrorCode::kNotFound);

  // The record survives so that an open handle can still use it.
  auto orphan = fixture.metadata->getattr(id);
  REQUIRE(orphan.ok());
  CHECK(orphan.value().isOrphan());
  CHECK(orphan.value().nlink == 0);

  auto orphans = fixture.metadata->listOrphans();
  REQUIRE(orphans.ok());
  REQUIRE(orphans.value().size() == 1);
  CHECK(orphans.value()[0] == id);

  REQUIRE_OK(fixture.metadata->removeInode(id));
  CHECK(fixture.metadata->getattr(id).status().code() == ErrorCode::kNotFound);
  CHECK(fixture.metadata->unlink(root, "file").code() == ErrorCode::kNotFound);
}

LITEFS_TEST(metadata_hard_links_share_an_inode) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto created = fixture.metadata->create(root, "first", Fixture::file());
  REQUIRE(created.ok());
  const InodeId id = created.value().id;

  auto linked = fixture.metadata->link(id, root, "second");
  REQUIRE(linked.ok());
  CHECK(linked.value().id == id);
  CHECK(linked.value().nlink == 2);

  CHECK(fixture.metadata->link(litefs::meta::kRootInodeId, root, "root-link").status().code() ==
        ErrorCode::kPermissionDenied);

  REQUIRE_OK(fixture.metadata->unlink(root, "first"));
  auto still_there = fixture.metadata->getattr(id);
  REQUIRE(still_there.ok());
  CHECK(!still_there.value().isOrphan());
  CHECK(still_there.value().nlink == 1);

  REQUIRE_OK(fixture.metadata->unlink(root, "second"));
  auto gone = fixture.metadata->getattr(id);
  REQUIRE(gone.ok());
  CHECK(gone.value().isOrphan());
  CHECK(fixture.metadata->removeInode(id).ok());
  CHECK(fixture.metadata->removeInode(root).code() == ErrorCode::kBusy);
}

LITEFS_TEST(metadata_directories_and_rmdir) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto dir = fixture.metadata->create(root, "dir", Fixture::directory());
  REQUIRE(dir.ok());
  CHECK(dir.value().nlink == 2);
  CHECK(dir.value().parent == root);

  auto root_inode = fixture.metadata->getattr(root);
  REQUIRE(root_inode.ok());
  CHECK(root_inode.value().nlink == 3);

  REQUIRE_OK(fixture.metadata->create(dir.value().id, "child", Fixture::file()));
  CHECK(fixture.metadata->rmdir(root, "dir").code() == ErrorCode::kNotEmpty);
  CHECK(fixture.metadata->unlink(dir.value().id, "child").ok());
  CHECK(fixture.metadata->unlink(root, "dir").code() == ErrorCode::kIsDirectory);
  CHECK(fixture.metadata->rmdir(root, "missing").code() == ErrorCode::kNotFound);
  REQUIRE_OK(fixture.metadata->rmdir(root, "dir"));
  CHECK(fixture.metadata->getattr(dir.value().id).status().code() == ErrorCode::kNotFound);
}

LITEFS_TEST(metadata_rename_moves_and_replaces) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto first = fixture.metadata->create(root, "first", Fixture::file());
  REQUIRE(first.ok());
  auto second = fixture.metadata->create(root, "second", Fixture::file());
  REQUIRE(second.ok());

  REQUIRE_OK(fixture.metadata->rename(root, "first", root, "renamed", 0));
  CHECK(fixture.metadata->lookup(root, "first").status().code() == ErrorCode::kNotFound);
  auto moved = fixture.metadata->lookup(root, "renamed");
  REQUIRE(moved.ok());
  CHECK(moved.value() == first.value().id);

  // Replacing an existing file orphans the inode it displaces.
  REQUIRE_OK(fixture.metadata->rename(root, "renamed", root, "second", 0));
  auto replaced = fixture.metadata->getattr(second.value().id);
  REQUIRE(replaced.ok());
  CHECK(replaced.value().isOrphan());
  auto survivor = fixture.metadata->lookup(root, "second");
  REQUIRE(survivor.ok());
  CHECK(survivor.value() == first.value().id);
}

LITEFS_TEST(metadata_rename_flags) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  REQUIRE_OK(fixture.metadata->create(root, "left", Fixture::file()));
  REQUIRE_OK(fixture.metadata->create(root, "right", Fixture::file()));

  CHECK(fixture.metadata->rename(root, "left", root, "right", litefs::meta::kRenameNoReplace)
            .code() == ErrorCode::kAlreadyExists);
  CHECK(fixture.metadata->rename(root, "left", root, "missing", litefs::meta::kRenameExchange)
            .code() == ErrorCode::kNotFound);
  CHECK(fixture.metadata
            ->rename(root, "left", root, "right",
                     litefs::meta::kRenameExchange | litefs::meta::kRenameNoReplace)
            .code() == ErrorCode::kInvalidArgument);

  auto left = fixture.metadata->lookup(root, "left");
  auto right = fixture.metadata->lookup(root, "right");
  REQUIRE(left.ok());
  REQUIRE(right.ok());
  REQUIRE_OK(fixture.metadata->rename(root, "left", root, "right", litefs::meta::kRenameExchange));
  auto swapped_left = fixture.metadata->lookup(root, "left");
  auto swapped_right = fixture.metadata->lookup(root, "right");
  REQUIRE(swapped_left.ok());
  REQUIRE(swapped_right.ok());
  CHECK(swapped_left.value() == right.value());
  CHECK(swapped_right.value() == left.value());
}

LITEFS_TEST(metadata_rename_rejects_directory_loops) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto outer = fixture.metadata->create(root, "outer", Fixture::directory());
  REQUIRE(outer.ok());
  auto inner = fixture.metadata->create(outer.value().id, "inner", Fixture::directory());
  REQUIRE(inner.ok());
  auto other = fixture.metadata->create(root, "other", Fixture::directory());
  REQUIRE(other.ok());

  // Moving a directory below one of its own descendants is refused.
  CHECK(fixture.metadata->rename(root, "outer", inner.value().id, "loop", 0).code() ==
        ErrorCode::kLoop);
  CHECK(fixture.metadata->rename(root, "outer", outer.value().id, "self", 0).code() ==
        ErrorCode::kLoop);

  // Moving it into a sibling is fine and re-parents it.
  REQUIRE_OK(fixture.metadata->rename(root, "outer", other.value().id, "moved", 0));
  auto parent = fixture.metadata->getattr(outer.value().id);
  REQUIRE(parent.ok());
  CHECK(parent.value().parent == other.value().id);
  CHECK(fixture.metadata->lookup(root, "outer").status().code() == ErrorCode::kNotFound);
  CHECK(fixture.metadata->lookup(other.value().id, "moved").ok());
}

LITEFS_TEST(metadata_symlinks_keep_their_target) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto link = fixture.metadata->create(root, "link", Fixture::symlink("../target"));
  REQUIRE(link.ok());
  CHECK(link.value().isSymlink());
  CHECK(link.value().symlink_target == "../target");
  CHECK(link.value().size == std::string("../target").size());
}

LITEFS_TEST(metadata_setattr_and_extend_size) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto created = fixture.metadata->create(root, "file", Fixture::file());
  REQUIRE(created.ok());
  const InodeId id = created.value().id;

  SetAttr update;
  update.mode = 0600;
  update.uid = 42;
  update.size = 4096;
  update.mtime_ns = 1'234'567'890'123'456'789LL;
  REQUIRE_OK(fixture.metadata->setattr(id, update));

  auto inode = fixture.metadata->getattr(id);
  REQUIRE(inode.ok());
  CHECK(inode.value().mode == 0600);
  CHECK(inode.value().uid == 42);
  CHECK(inode.value().size == 4096);
  CHECK(inode.value().mtime_ns == 1'234'567'890'123'456'789LL);
  CHECK(inode.value().truncate_ver == 1);

  // extendSize only ever grows a file.
  REQUIRE_OK(fixture.metadata->extendSize(id, 8192));
  REQUIRE_OK(fixture.metadata->extendSize(id, 1024));
  inode = fixture.metadata->getattr(id);
  REQUIRE(inode.ok());
  CHECK(inode.value().size == 8192);

  CHECK(fixture.metadata->extendSize(root, 16).code() == ErrorCode::kInvalidArgument);
  CHECK(fixture.metadata->setattr(999999, update).code() == ErrorCode::kNotFound);
}

LITEFS_TEST(metadata_inode_ids_are_unique_and_increasing) {
  Fixture fixture;
  REQUIRE(fixture.metadata != nullptr);

  auto first = fixture.metadata->allocateInodeId();
  auto second = fixture.metadata->allocateInodeId();
  REQUIRE(first.ok());
  REQUIRE(second.ok());
  CHECK(first.value() != second.value());
  CHECK(second.value() > first.value());
}

LITEFS_TEST(metadata_inode_encoding_round_trips) {
  Inode inode;
  inode.id = 0x0102030405060708ULL;
  inode.type = FileType::kSymlink;
  inode.mode = 0755;
  inode.uid = 1000;
  inode.gid = 2000;
  inode.nlink = 3;
  inode.rdev = 7;
  inode.flags = litefs::meta::kInodeFlagOrphan;
  inode.size = 1ULL << 40;
  inode.truncate_ver = 9;
  inode.atime_ns = 111;
  inode.mtime_ns = 222;
  inode.ctime_ns = 333;
  inode.parent = 42;
  inode.symlink_target = "/somewhere/else";

  const std::string encoded = inode.encode();
  auto decoded = Inode::decode(encoded);
  REQUIRE(decoded.ok());
  CHECK(decoded.value().id == inode.id);
  CHECK(decoded.value().type == inode.type);
  CHECK(decoded.value().mode == inode.mode);
  CHECK(decoded.value().uid == inode.uid);
  CHECK(decoded.value().gid == inode.gid);
  CHECK(decoded.value().nlink == inode.nlink);
  CHECK(decoded.value().rdev == inode.rdev);
  CHECK(decoded.value().flags == inode.flags);
  CHECK(decoded.value().size == inode.size);
  CHECK(decoded.value().truncate_ver == inode.truncate_ver);
  CHECK(decoded.value().atime_ns == inode.atime_ns);
  CHECK(decoded.value().mtime_ns == inode.mtime_ns);
  CHECK(decoded.value().ctime_ns == inode.ctime_ns);
  CHECK(decoded.value().parent == inode.parent);
  CHECK(decoded.value().symlink_target == inode.symlink_target);

  CHECK(!Inode::decode("short").ok());
}
