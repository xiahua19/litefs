// End-to-end tests for the FUSE wire-protocol server.
//
// The server only needs a descriptor that preserves message boundaries, so the
// tests drive it over a socketpair instead of a real /dev/fuse mount: the
// protocol layer stays testable on a machine without CAP_SYS_ADMIN.

#include <fcntl.h>
#include <linux/fuse.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "litefs/fuse/ufuse_server.h"
#include "litefs/vfs/file_system.h"
#include "test_framework.h"

namespace {

using litefs::Status;
using litefs::fuse::UfuseOptions;
using litefs::fuse::UfuseServer;
using litefs::testing::TempDir;
using litefs::vfs::FileSystem;
using litefs::vfs::FileSystemOptions;

constexpr uint64_t kRoot = FUSE_ROOT_ID;
constexpr uint32_t kBlockSize = 4096;
constexpr uint32_t kChunkSize = 16 * kBlockSize;
constexpr size_t kMaxWrite = size_t{64} * 1024;
constexpr size_t kReceiveBufferSize = 1U << 20;

struct Reply {
  uint64_t unique{0};
  int32_t error{0};
  std::vector<uint8_t> data;
};

struct CreateOut {
  struct fuse_entry_out entry;
  struct fuse_open_out open;
};

template<typename T>
void appendStruct(std::string* out, const T& value) {
  out->append(reinterpret_cast<const char*>(&value), sizeof(T));
}

template<typename T>
T readStruct(const Reply& reply, size_t offset = 0) {
  T value{};
  REQUIRE(reply.data.size() >= offset + sizeof(T));
  std::memcpy(&value, reply.data.data() + offset, sizeof(T));
  return value;
}

std::string namePayload(std::string_view name) {
  std::string payload(name);
  payload.push_back('\0');
  return payload;
}

std::string pattern(size_t size, uint8_t seed = 0) {
  std::string data(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    data[i] = static_cast<char>((i * 131 + seed) & 0xff);
  }
  return data;
}

// Speaks the kernel side of the protocol: one request datagram out, one reply
// datagram in.
class ProtocolClient {
 public:
  explicit ProtocolClient(int fd) : fd_(fd), buffer_(kReceiveBufferSize) {}

  uint64_t send(uint32_t opcode, uint64_t nodeid, const std::string& payload) {
    const uint64_t unique = next_unique_++;
    struct fuse_in_header header {};
    header.len = static_cast<uint32_t>(sizeof(header) + payload.size());
    header.opcode = opcode;
    header.unique = unique;
    header.nodeid = nodeid;
    header.uid = 0;
    header.gid = 0;
    header.pid = static_cast<uint32_t>(::getpid());
    header.total_extlen = 0;

    std::string message;
    message.reserve(header.len);
    appendStruct(&message, header);
    message.append(payload);

    ssize_t written = -1;
    do {
      written = ::send(fd_, message.data(), message.size(), MSG_NOSIGNAL);
    } while (written < 0 && errno == EINTR);
    REQUIRE(written == static_cast<ssize_t>(message.size()));
    return unique;
  }

  Reply receive() {
    ssize_t size = -1;
    do {
      size = ::recv(fd_, buffer_.data(), buffer_.size(), 0);
    } while (size < 0 && errno == EINTR);
    REQUIRE(size >= static_cast<ssize_t>(sizeof(struct fuse_out_header)));

    struct fuse_out_header header {};
    std::memcpy(&header, buffer_.data(), sizeof(header));
    Reply reply;
    reply.unique = header.unique;
    reply.error = header.error;
    if (header.error == 0 && header.len > sizeof(header)) {
      const size_t body =
          std::min<size_t>(header.len - sizeof(header), static_cast<size_t>(size) - sizeof(header));
      reply.data.assign(buffer_.begin() + static_cast<long>(sizeof(header)),
                        buffer_.begin() + static_cast<long>(sizeof(header) + body));
    }
    return reply;
  }

  Reply call(uint32_t opcode, uint64_t nodeid, const std::string& payload) {
    const uint64_t unique = send(opcode, nodeid, payload);
    Reply reply = receive();
    REQUIRE(reply.unique == unique);
    return reply;
  }

 private:
  int fd_;
  uint64_t next_unique_{1};
  std::vector<uint8_t> buffer_;
};

struct Fixture {
  TempDir directory;
  std::unique_ptr<FileSystem> file_system;
  int server_fd{-1};
  int client_fd{-1};
  std::unique_ptr<UfuseServer> server;
  std::thread thread;
  Status serve_status;
  ProtocolClient client{-1};

  Fixture() : client(-1) {
    ::signal(SIGPIPE, SIG_IGN);

    FileSystemOptions options;
    options.meta_directory = directory.sub("meta");
    options.data_directory = directory.sub("data");
    options.chunk_size = kChunkSize;
    options.block_size = kBlockSize;
    options.sync_metadata = false;
    options.io_threads = 4;
    auto opened = FileSystem::open(options);
    REQUIRE(opened.ok());
    file_system = std::move(opened).value();

    int pair[2] = {-1, -1};
    REQUIRE(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0);
    server_fd = pair[0];
    client_fd = pair[1];
    const int buffer_bytes = 4 << 20;
    for (const int fd : pair) {
      ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_bytes, sizeof(buffer_bytes));
      ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_bytes, sizeof(buffer_bytes));
    }

    UfuseOptions ufuse;
    ufuse.worker_threads = 4;
    ufuse.max_write = kMaxWrite;
    ufuse.max_read = kMaxWrite;
    ufuse.max_readahead = kMaxWrite;
    server = std::make_unique<UfuseServer>(*file_system, ufuse);
    thread = std::thread([this] { serve_status = server->serve(server_fd); });

    client = ProtocolClient(client_fd);
  }

  ~Fixture() {
    server->requestStop();
    ::shutdown(client_fd, SHUT_RDWR);
    if (thread.joinable()) {
      thread.join();
    }
    ::close(client_fd);
    ::close(server_fd);
  }

  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  void handshake() {
    struct fuse_init_in in {};
    in.major = FUSE_KERNEL_VERSION;
    in.minor = FUSE_KERNEL_MINOR_VERSION;
    in.max_readahead = static_cast<uint32_t>(kMaxWrite);
    in.flags = FUSE_ASYNC_READ | FUSE_MAX_PAGES | FUSE_DO_READDIRPLUS | FUSE_PARALLEL_DIROPS;
    std::string payload;
    appendStruct(&payload, in);
    const Reply reply = client.call(FUSE_INIT, 0, payload);
    REQUIRE(reply.error == 0);
  }

  struct fuse_entry_out lookup(uint64_t parent, std::string_view name) {
    const Reply reply = client.call(FUSE_LOOKUP, parent, namePayload(name));
    REQUIRE(reply.error == 0);
    return readStruct<struct fuse_entry_out>(reply);
  }

  CreateOut create(uint64_t parent, std::string_view name, uint32_t mode) {
    struct fuse_create_in in {};
    in.flags = O_RDWR;
    in.mode = mode;
    std::string payload;
    appendStruct(&payload, in);
    payload.append(namePayload(name));
    const Reply reply = client.call(FUSE_CREATE, parent, payload);
    REQUIRE(reply.error == 0);
    return readStruct<CreateOut>(reply);
  }

  uint64_t mkdir(uint64_t parent, std::string_view name) {
    struct fuse_mkdir_in in {};
    in.mode = 0755;
    std::string payload;
    appendStruct(&payload, in);
    payload.append(namePayload(name));
    const Reply reply = client.call(FUSE_MKDIR, parent, payload);
    REQUIRE(reply.error == 0);
    return readStruct<struct fuse_entry_out>(reply).nodeid;
  }

  uint32_t write(uint64_t handle, uint64_t offset, const std::string& data) {
    struct fuse_write_in in {};
    in.fh = handle;
    in.offset = offset;
    in.size = static_cast<uint32_t>(data.size());
    std::string payload;
    appendStruct(&payload, in);
    payload.append(data);
    const Reply reply = client.call(FUSE_WRITE, 0, payload);
    REQUIRE(reply.error == 0);
    return readStruct<struct fuse_write_out>(reply).size;
  }

  Reply read(uint64_t handle, uint64_t offset, uint32_t size) {
    struct fuse_read_in in {};
    in.fh = handle;
    in.offset = offset;
    in.size = size;
    std::string payload;
    appendStruct(&payload, in);
    return client.call(FUSE_READ, 0, payload);
  }

  struct fuse_attr_out getattr(uint64_t nodeid) {
    struct fuse_getattr_in in {};
    std::string payload;
    appendStruct(&payload, in);
    const Reply reply = client.call(FUSE_GETATTR, nodeid, payload);
    REQUIRE(reply.error == 0);
    return readStruct<struct fuse_attr_out>(reply);
  }

  int32_t release(uint64_t handle) {
    struct fuse_release_in in {};
    in.fh = handle;
    std::string payload;
    appendStruct(&payload, in);
    return client.call(FUSE_RELEASE, 0, payload).error;
  }

  uint64_t opendir(uint64_t nodeid) {
    struct fuse_open_in in {};
    std::string payload;
    appendStruct(&payload, in);
    const Reply reply = client.call(FUSE_OPENDIR, nodeid, payload);
    REQUIRE(reply.error == 0);
    return readStruct<struct fuse_open_out>(reply).fh;
  }

  std::vector<std::string> readdir(uint32_t opcode, uint64_t handle, uint64_t offset,
                                   uint32_t size) {
    struct fuse_read_in in {};
    in.fh = handle;
    in.offset = offset;
    in.size = size;
    std::string payload;
    appendStruct(&payload, in);
    const Reply reply = client.call(opcode, 0, payload);
    REQUIRE(reply.error == 0);

    // A READDIRPLUS record carries the entry attributes in front of the dirent.
    const size_t dirent_offset =
        opcode == FUSE_READDIRPLUS ? offsetof(struct fuse_direntplus, dirent) : 0;
    const size_t name_offset = dirent_offset + FUSE_NAME_OFFSET;

    std::vector<std::string> names;
    size_t position = 0;
    while (position + name_offset <= reply.data.size()) {
      const uint8_t* dirent = reply.data.data() + position + dirent_offset;
      uint64_t ino = 0;
      uint32_t namelen = 0;
      std::memcpy(&ino, dirent, sizeof(ino));
      std::memcpy(&namelen, dirent + 2 * sizeof(uint64_t), sizeof(namelen));
      REQUIRE(ino != 0);
      REQUIRE(position + name_offset + namelen <= reply.data.size());
      names.emplace_back(reinterpret_cast<const char*>(reply.data.data()) + position + name_offset,
                         namelen);
      position += FUSE_DIRENT_ALIGN(name_offset + namelen);
    }
    return names;
  }

  int32_t readdirRaw(uint64_t handle, uint32_t size) {
    struct fuse_read_in in {};
    in.fh = handle;
    in.size = size;
    std::string payload;
    appendStruct(&payload, in);
    return client.call(FUSE_READDIR, 0, payload).error;
  }

  void releasedir(uint64_t handle) {
    struct fuse_release_in in {};
    in.fh = handle;
    std::string payload;
    appendStruct(&payload, in);
    const Reply reply = client.call(FUSE_RELEASEDIR, 0, payload);
    REQUIRE(reply.error == 0);
  }

  int32_t rename(uint64_t old_parent, std::string_view old_name, uint64_t new_parent,
                 std::string_view new_name) {
    struct fuse_rename_in in {};
    in.newdir = new_parent;
    std::string payload;
    appendStruct(&payload, in);
    payload.append(namePayload(old_name));
    payload.append(namePayload(new_name));
    return client.call(FUSE_RENAME, old_parent, payload).error;
  }
};

}  // namespace

LITEFS_TEST(ufuse_init_negotiates_the_protocol) {
  Fixture fixture;

  struct fuse_init_in in {};
  in.major = FUSE_KERNEL_VERSION;
  in.minor = FUSE_KERNEL_MINOR_VERSION;
  in.max_readahead = static_cast<uint32_t>(kMaxWrite);
  in.flags = FUSE_ASYNC_READ | FUSE_MAX_PAGES | FUSE_DO_READDIRPLUS;
  std::string payload;
  appendStruct(&payload, in);

  const Reply reply = fixture.client.call(FUSE_INIT, 0, payload);
  REQUIRE(reply.error == 0);
  const auto out = readStruct<struct fuse_init_out>(reply);
  CHECK(out.major == FUSE_KERNEL_VERSION);
  CHECK(out.minor <= FUSE_KERNEL_MINOR_VERSION);
  CHECK(out.max_write == kMaxWrite);
  CHECK(out.max_readahead == kMaxWrite);
  CHECK(out.max_background == 32);
  CHECK((out.flags & FUSE_DO_READDIRPLUS) != 0);
  CHECK((out.flags & FUSE_ASYNC_READ) != 0);

  // An unknown major version is rejected rather than mis-parsed.
  in.major = FUSE_KERNEL_VERSION + 1;
  std::string bad;
  appendStruct(&bad, in);
  CHECK(fixture.client.call(FUSE_INIT, 0, bad).error == -EPROTO);
}

LITEFS_TEST(ufuse_create_write_read_and_getattr) {
  Fixture fixture;
  fixture.handshake();

  const CreateOut created = fixture.create(kRoot, "file", 0644);
  CHECK(created.entry.nodeid != 0);
  CHECK((created.entry.attr.mode & S_IFMT) == S_IFREG);
  CHECK((created.entry.attr.mode & 07777) == 0644);
  CHECK(created.entry.attr.size == 0);

  const std::string data = pattern(5000, 3);
  CHECK(fixture.write(created.open.fh, 0, data) == data.size());
  CHECK(fixture.getattr(created.entry.nodeid).attr.size == data.size());

  const Reply read = fixture.read(created.open.fh, 0, 8192);
  REQUIRE(read.error == 0);
  CHECK(read.data.size() == data.size());
  CHECK(std::string(read.data.begin(), read.data.end()) == data);

  // A read that starts at the end of the file returns no bytes at all.
  const Reply tail = fixture.read(created.open.fh, data.size(), 100);
  REQUIRE(tail.error == 0);
  CHECK(tail.data.empty());

  // A partial read in the middle.
  const Reply middle = fixture.read(created.open.fh, 1000, 100);
  REQUIRE(middle.error == 0);
  CHECK(std::string(middle.data.begin(), middle.data.end()) == data.substr(1000, 100));

  CHECK(fixture.release(created.open.fh) == 0);
}

LITEFS_TEST(ufuse_writes_span_multiple_chunks) {
  Fixture fixture;
  fixture.handshake();

  const CreateOut created = fixture.create(kRoot, "big", 0644);
  const std::string first = pattern(kMaxWrite, 1);
  const std::string second = pattern(kMaxWrite, 2);
  CHECK(fixture.write(created.open.fh, 0, first) == first.size());
  CHECK(fixture.write(created.open.fh, kMaxWrite, second) == second.size());
  CHECK(fixture.getattr(created.entry.nodeid).attr.size == 2 * kMaxWrite);

  const Reply read = fixture.read(created.open.fh, 0, static_cast<uint32_t>(2 * kMaxWrite));
  REQUIRE(read.error == 0);
  REQUIRE(read.data.size() == 2 * kMaxWrite);
  CHECK(std::string(read.data.begin(), read.data.begin() + static_cast<long>(kMaxWrite)) == first);
  CHECK(std::string(read.data.begin() + static_cast<long>(kMaxWrite), read.data.end()) == second);

  // Truncating through SETATTR releases the second chunk.
  struct fuse_setattr_in in {};
  in.valid = FATTR_SIZE;
  in.size = kMaxWrite / 2;
  std::string payload;
  appendStruct(&payload, in);
  const Reply truncated = fixture.client.call(FUSE_SETATTR, created.entry.nodeid, payload);
  REQUIRE(truncated.error == 0);
  const auto attr = readStruct<struct fuse_attr_out>(truncated);
  CHECK(attr.attr.size == kMaxWrite / 2);

  const Reply after = fixture.read(created.open.fh, 0, static_cast<uint32_t>(kMaxWrite));
  REQUIRE(after.error == 0);
  CHECK(after.data.size() == kMaxWrite / 2);
  CHECK(std::string(after.data.begin(), after.data.end()) == first.substr(0, kMaxWrite / 2));

  CHECK(fixture.release(created.open.fh) == 0);
}

LITEFS_TEST(ufuse_directory_operations) {
  Fixture fixture;
  fixture.handshake();

  const uint64_t dir = fixture.mkdir(kRoot, "dir");
  fixture.create(dir, "child", 0644);
  fixture.create(dir, "another", 0644);

  const uint64_t handle = fixture.opendir(dir);
  const std::vector<std::string> expected = {".", "..", "another", "child"};
  CHECK(fixture.readdir(FUSE_READDIR, handle, 0, 4096) == expected);

  // Paging: the offset of an entry is its index plus one.
  const std::vector<std::string> page = fixture.readdir(FUSE_READDIR, handle, 2, 4096);
  CHECK(page == std::vector<std::string>({"another", "child"}));
  CHECK(fixture.readdir(FUSE_READDIR, handle, 4, 4096).empty());

  // READDIRPLUS carries the attributes of every entry.
  const std::vector<std::string> plus = fixture.readdir(FUSE_READDIRPLUS, handle, 0, 8192);
  CHECK(plus == expected);
  fixture.releasedir(handle);

  // An unknown directory handle is a hard error, not a crash.
  CHECK(fixture.readdirRaw(handle, 4096) == -EBADF);

  CHECK(fixture.client.call(FUSE_RMDIR, kRoot, namePayload("dir")).error == -ENOTEMPTY);
  CHECK(fixture.client.call(FUSE_UNLINK, dir, namePayload("child")).error == 0);
  CHECK(fixture.client.call(FUSE_UNLINK, dir, namePayload("another")).error == 0);
  CHECK(fixture.client.call(FUSE_RMDIR, kRoot, namePayload("dir")).error == 0);
  CHECK(fixture.client.call(FUSE_LOOKUP, kRoot, namePayload("dir")).error == -ENOENT);
}

LITEFS_TEST(ufuse_namespace_operations) {
  Fixture fixture;
  fixture.handshake();

  const CreateOut file = fixture.create(kRoot, "file", 0644);
  CHECK(fixture.rename(kRoot, "file", kRoot, "moved") == 0);
  CHECK(fixture.client.call(FUSE_LOOKUP, kRoot, namePayload("file")).error == -ENOENT);
  const struct fuse_entry_out moved = fixture.lookup(kRoot, "moved");
  CHECK(moved.nodeid == file.entry.nodeid);
  CHECK(fixture.release(file.open.fh) == 0);

  // A hard link shares the inode and bumps the link count.
  struct fuse_link_in link_in {};
  link_in.oldnodeid = moved.nodeid;
  std::string link_payload;
  appendStruct(&link_payload, link_in);
  link_payload.append(namePayload("alias"));
  const Reply linked = fixture.client.call(FUSE_LINK, kRoot, link_payload);
  REQUIRE(linked.error == 0);
  CHECK(readStruct<struct fuse_entry_out>(linked).attr.nlink == 2);

  // Symlinks keep their target verbatim.
  std::string symlink_payload = namePayload("link");
  symlink_payload.append(namePayload("moved"));
  const Reply symlink = fixture.client.call(FUSE_SYMLINK, kRoot, symlink_payload);
  REQUIRE(symlink.error == 0);
  const uint64_t symlink_id = readStruct<struct fuse_entry_out>(symlink).nodeid;
  const Reply target = fixture.client.call(FUSE_READLINK, symlink_id, {});
  REQUIRE(target.error == 0);
  CHECK(std::string(target.data.begin(), target.data.end()) == "moved");

  // RENAME2 refuses to replace an existing name when asked not to.
  struct fuse_rename2_in rename2 {};
  rename2.newdir = kRoot;
  rename2.flags = RENAME_NOREPLACE;
  std::string rename_payload;
  appendStruct(&rename_payload, rename2);
  rename_payload.append(namePayload("moved"));
  rename_payload.append(namePayload("alias"));
  CHECK(fixture.client.call(FUSE_RENAME2, kRoot, rename_payload).error == -EEXIST);

  CHECK(fixture.client.call(FUSE_UNLINK, kRoot, namePayload("alias")).error == 0);
  CHECK(fixture.client.call(FUSE_UNLINK, kRoot, namePayload("moved")).error == 0);
  CHECK(fixture.client.call(FUSE_UNLINK, kRoot, namePayload("link")).error == 0);
}

LITEFS_TEST(ufuse_reports_errors_like_the_kernel) {
  Fixture fixture;
  fixture.handshake();

  CHECK(fixture.client.call(FUSE_LOOKUP, kRoot, namePayload("missing")).error == -ENOENT);
  CHECK(fixture.client.call(9999, kRoot, {}).error == -ENOSYS);
  CHECK(fixture.client.call(FUSE_GETATTR, 987654, {}).error == -ENOENT);

  const uint64_t dir = fixture.mkdir(kRoot, "dir");
  CHECK(fixture.client.call(FUSE_UNLINK, kRoot, namePayload("dir")).error == -EISDIR);

  // A truncated request body is rejected instead of being read out of bounds.
  struct fuse_write_in in {};
  in.fh = 0;
  in.offset = 0;
  in.size = 4096;
  std::string payload;
  appendStruct(&payload, in);
  CHECK(fixture.client.call(FUSE_WRITE, 0, payload).error == -EINVAL);

  // Reading through a handle that was never opened fails rather than crashing.
  struct fuse_read_in read_in {};
  read_in.fh = 4242;
  read_in.size = 16;
  std::string read_payload;
  appendStruct(&read_payload, read_in);
  CHECK(fixture.client.call(FUSE_READ, 0, read_payload).error < 0);

  // ACCESS is delegated to the kernel's own permission checks.
  CHECK(fixture.client.call(FUSE_ACCESS, dir, {}).error == 0);
}

LITEFS_TEST(ufuse_pipelines_requests_and_replies_out_of_order) {
  Fixture fixture;
  fixture.handshake();

  const CreateOut created = fixture.create(kRoot, "file", 0644);
  const std::string data = pattern(1234, 9);
  CHECK(fixture.write(created.open.fh, 0, data) == data.size());

  constexpr size_t kRequests = 64;
  struct fuse_getattr_in in {};
  std::string payload;
  appendStruct(&payload, in);

  std::vector<uint64_t> pending;
  pending.reserve(kRequests);
  for (size_t i = 0; i < kRequests; ++i) {
    pending.push_back(fixture.client.send(FUSE_GETATTR, created.entry.nodeid, payload));
  }

  std::map<uint64_t, Reply> replies;
  for (size_t i = 0; i < kRequests; ++i) {
    Reply reply = fixture.client.receive();
    replies.emplace(reply.unique, std::move(reply));
  }
  REQUIRE(replies.size() == kRequests);
  for (const uint64_t unique : pending) {
    const auto it = replies.find(unique);
    REQUIRE(it != replies.end());
    CHECK(it->second.error == 0);
    CHECK(readStruct<struct fuse_attr_out>(it->second).attr.size == data.size());
  }

  CHECK(fixture.release(created.open.fh) == 0);
}

LITEFS_TEST(ufuse_statfs_and_destroy) {
  Fixture fixture;
  fixture.handshake();

  const Reply statfs = fixture.client.call(FUSE_STATFS, kRoot, {});
  REQUIRE(statfs.error == 0);
  const auto out = readStruct<struct fuse_statfs_out>(statfs);
  CHECK(out.st.blocks > 0);
  CHECK(out.st.bfree <= out.st.blocks);
  CHECK(out.st.namelen == 255);

  const Reply destroy = fixture.client.call(FUSE_DESTROY, 0, {});
  CHECK(destroy.error == 0);

  fixture.server->requestStop();
  fixture.thread.join();
  CHECK(fixture.serve_status.ok());
}
