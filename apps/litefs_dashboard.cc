// litefs_dashboard: a small HTTP observer for a litefs file system.
//
// It serves one dependency-free page (see dashboard_page.h) and a handful of
// JSON endpoints that expose the two planes of the file system:
//
//   metadata plane  the transactional key/value store — version, WAL size,
//                   live keys, inode records, directory entries, raw keys
//   storage plane   the chunk files — per-chunk length, capacity and on-disk
//                   size, the distribution over the 256 shard directories and
//                   a full CRC32C verification
//
// The server is deliberately minimal: one request per connection, no keep
// alive, a fixed set of routes and no external dependencies.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "app_options.h"
#include "dashboard_page.h"
#include "litefs/common/bytes.h"
#include "litefs/common/file_util.h"
#include "litefs/common/log.h"
#include "litefs/common/status.h"
#include "litefs/kv/kv_store.h"
#include "litefs/meta/inode.h"
#include "litefs/meta/keys.h"
#include "litefs/storage/chunk_id.h"
#include "litefs/usr/client.h"
#include "litefs/vfs/file_system.h"

namespace {

using litefs::Result;
using litefs::Status;
using litefs::vfs::FileSystem;

namespace kv = litefs::kv;
namespace vfs = litefs::vfs;
namespace meta = litefs::meta;
namespace storage = litefs::storage;

constexpr size_t kShardCount = 256;
constexpr size_t kScanLimit = 200000;
constexpr size_t kMaxPageSize = 500;
constexpr size_t kMaxKeyLimit = 1000;
constexpr size_t kMaxFailures = 32;
constexpr size_t kMaxRequestBytes = size_t{16} * 1024U;
constexpr int kMaxConnections = 32;
constexpr auto kSnapshotTtl = std::chrono::milliseconds(1500);

volatile std::sig_atomic_t g_stop = 0;

void onSignal(int /*signal*/) {
  g_stop = 1;
}

// --------------------------------------------------------------------------
// JSON
// --------------------------------------------------------------------------

// Minimal streaming writer: it tracks whether a separator is needed so that
// callers never have to.
class JsonWriter {
 public:
  void beginObject() { open('{'); }
  void endObject() { close('}'); }
  void beginArray() { open('['); }
  void endArray() { close(']'); }

  void key(std::string_view name) {
    separator();
    appendString(name);
    out_.push_back(':');
    after_key_ = true;
  }
  void string(std::string_view value) {
    separator();
    appendString(value);
  }
  void unsignedNumber(uint64_t value) {
    separator();
    out_.append(std::to_string(value));
  }
  void signedNumber(int64_t value) {
    separator();
    out_.append(std::to_string(value));
  }
  void boolean(bool value) {
    separator();
    out_.append(value ? "true" : "false");
  }

  [[nodiscard]] std::string take() { return std::move(out_); }

 private:
  void open(char brace) {
    separator();
    out_.push_back(brace);
    first_.push_back(true);
  }
  void close(char brace) {
    out_.push_back(brace);
    first_.pop_back();
  }
  void separator() {
    if (after_key_) {
      after_key_ = false;
      return;
    }
    if (first_.empty()) {
      return;
    }
    if (!first_.back()) {
      out_.push_back(',');
    }
    first_.back() = false;
  }
  void appendString(std::string_view value) {
    out_.push_back('"');
    for (const char raw : value) {
      const auto byte = static_cast<uint8_t>(raw);
      switch (byte) {
        case '"':
          out_.append("\\\"");
          break;
        case '\\':
          out_.append("\\\\");
          break;
        case '\n':
          out_.append("\\n");
          break;
        case '\r':
          out_.append("\\r");
          break;
        case '\t':
          out_.append("\\t");
          break;
        default:
          if (byte < 0x20U) {
            char escape[8];
            std::snprintf(escape, sizeof(escape), "\\u%04x", static_cast<unsigned>(byte));
            out_.append(escape);
          } else {
            out_.push_back(raw);
          }
          break;
      }
    }
    out_.push_back('"');
  }

  std::string out_;
  std::vector<bool> first_;
  bool after_key_{false};
};

// --------------------------------------------------------------------------
// Formatting helpers
// --------------------------------------------------------------------------

std::string_view fileTypeName(meta::FileType type) {
  switch (type) {
    case meta::FileType::kRegular:
      return "regular";
    case meta::FileType::kDirectory:
      return "directory";
    case meta::FileType::kSymlink:
      return "symlink";
    case meta::FileType::kCharDevice:
      return "char-device";
    case meta::FileType::kBlockDevice:
      return "block-device";
    case meta::FileType::kFifo:
      return "fifo";
    case meta::FileType::kSocket:
      return "socket";
  }
  return "unknown";
}

std::string formatMode(uint32_t mode) {
  char text[16];
  std::snprintf(text, sizeof(text), "%04o", static_cast<unsigned>(mode & 07777U));
  return text;
}

std::string toHex(std::string_view bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const char raw : bytes) {
    const auto byte = static_cast<uint8_t>(raw);
    out.push_back(kDigits[byte >> 4]);
    out.push_back(kDigits[byte & 0x0fU]);
  }
  return out;
}

std::string shardName(const storage::ChunkId& chunk) {
  char name[8];
  std::snprintf(name, sizeof(name), "%02x",
                static_cast<unsigned>(chunk.bytes[7] ^ chunk.bytes[15]));
  return name;
}

// Mirrors LocalChunkStore::chunkPath so that the observer can report the
// on-disk size of a chunk without opening it.
std::string chunkPath(const std::string& directory, const storage::ChunkId& chunk) {
  std::string path = directory;
  path.append("/shards/").append(shardName(chunk)).append("/").append(chunk.toHex()).append(".chk");
  return path;
}

// Renders a metadata key and its value in a form a human can read.
void describeKey(std::string_view key, std::string_view value, std::string* text,
                 std::string* decoded) {
  const size_t prefix_size = meta::kInodePrefix.size();
  if (key.size() == prefix_size + sizeof(meta::InodeId) &&
      key.substr(0, prefix_size) == meta::kInodePrefix) {
    const meta::InodeId id = litefs::getFixed64(key, prefix_size);
    text->assign("INOD|").append(std::to_string(id));
    auto inode = meta::Inode::decode(value);
    if (!inode.ok()) {
      decoded->assign("<undecodable>");
      return;
    }
    const meta::Inode& record = inode.value();
    decoded->assign("type=").append(fileTypeName(record.type));
    decoded->append(" mode=").append(formatMode(record.mode));
    decoded->append(" nlink=").append(std::to_string(record.nlink));
    decoded->append(" size=").append(std::to_string(record.size));
    if (record.isOrphan()) {
      decoded->append(" orphan");
    }
    if (record.isSymlink()) {
      decoded->append(" -> ").append(record.symlink_target);
    }
    return;
  }

  if (key.size() > prefix_size + sizeof(meta::InodeId) &&
      key.substr(0, prefix_size) == meta::kDirEntryPrefix) {
    const meta::InodeId parent = litefs::getFixed64(key, prefix_size);
    const std::string_view name = key.substr(prefix_size + sizeof(meta::InodeId));
    text->assign("DENT|").append(std::to_string(parent)).append("|").append(name);
    auto entry = meta::decodeDirEntry(name, value);
    if (!entry.ok()) {
      decoded->assign("<undecodable>");
      return;
    }
    decoded->assign("ino=").append(std::to_string(entry.value().ino));
    decoded->append(" type=").append(fileTypeName(entry.value().type));
    return;
  }

  if (key == meta::kNextInodeIdKey && value.size() == sizeof(meta::InodeId)) {
    text->assign(key);
    decoded->assign("next inode id = ").append(std::to_string(litefs::getFixed64(value, 0)));
    return;
  }

  text->assign(key);
  decoded->clear();
}

// --------------------------------------------------------------------------
// Snapshot of both planes
// --------------------------------------------------------------------------

struct InodeRow {
  meta::InodeId id{0};
  meta::FileType type{meta::FileType::kRegular};
  uint32_t mode{0};
  uint32_t nlink{0};
  uint64_t size{0};
  int64_t mtime_ns{0};
  bool orphan{false};
};

struct ChunkRow {
  storage::ChunkId id;
  meta::InodeId inode{0};
  uint32_t index{0};
  uint32_t length{0};
  uint32_t capacity{0};
  uint64_t physical{0};
  std::string shard;
};

struct Snapshot {
  kv::MvccStoreStats stats;
  uint64_t version{0};
  std::vector<InodeRow> inodes;
  bool inodes_truncated{false};
  std::vector<ChunkRow> chunks;
  std::array<uint64_t, kShardCount> shards{};
  uint64_t logical_bytes{0};
  uint64_t physical_bytes{0};
  vfs::StatFs capacity;
};

Status buildSnapshot(FileSystem& file_system, const std::string& data_directory, Snapshot* out) {
  Snapshot snapshot;
  snapshot.stats = file_system.store().stats();
  snapshot.version = file_system.store().lastVersion();

  auto txn_result = file_system.store().begin(/*read_only=*/true);
  if (!txn_result.ok()) {
    return txn_result.status();
  }
  auto txn = std::move(txn_result).value();

  std::string inode_end(meta::kInodePrefix);
  if (!litefs::incrementBytes(inode_end)) {
    inode_end.append(1, '\xff');
  }
  auto records = txn->scan(meta::kInodePrefix, inode_end, kScanLimit, /*snapshot=*/true);
  if (!records.ok()) {
    return records.status();
  }
  snapshot.inodes_truncated = records.value().size() >= kScanLimit;
  snapshot.inodes.reserve(records.value().size());
  for (const auto& record : records.value()) {
    auto inode = meta::Inode::decode(record.value);
    if (!inode.ok()) {
      LITEFS_LOG(Warn, "skipping undecodable inode record: %s", inode.status().message().c_str());
      continue;
    }
    const meta::Inode& source = inode.value();
    InodeRow row;
    row.id = source.id;
    row.type = source.type;
    row.mode = source.mode;
    row.nlink = source.nlink;
    row.size = source.size;
    row.mtime_ns = source.mtime_ns;
    row.orphan = source.isOrphan();
    snapshot.inodes.push_back(row);
  }
  std::sort(snapshot.inodes.begin(), snapshot.inodes.end(),
            [](const InodeRow& left, const InodeRow& right) { return left.id < right.id; });

  auto chunks = file_system.chunkStore().listChunks();
  if (!chunks.ok()) {
    return chunks.status();
  }
  snapshot.chunks.reserve(chunks.value().size());
  for (const auto& chunk : chunks.value()) {
    ChunkRow row;
    row.id = chunk;
    row.inode = chunk.inode();
    row.index = chunk.index();
    row.shard = shardName(chunk);
    auto info = file_system.chunkStore().queryChunk(chunk);
    if (info.ok()) {
      row.length = info.value().length;
      row.capacity = info.value().capacity;
    }
    auto size = litefs::fileSize(chunkPath(data_directory, chunk));
    row.physical = size.ok() ? size.value() : 0;
    snapshot.logical_bytes += row.length;
    snapshot.physical_bytes += row.physical;
    ++snapshot.shards[static_cast<size_t>(chunk.bytes[7] ^ chunk.bytes[15])];
    snapshot.chunks.push_back(std::move(row));
  }
  std::sort(snapshot.chunks.begin(), snapshot.chunks.end(),
            [](const ChunkRow& left, const ChunkRow& right) {
              return left.inode != right.inode ? left.inode < right.inode
                                               : left.index < right.index;
            });

  auto capacity = file_system.statfs();
  if (capacity.ok()) {
    snapshot.capacity = capacity.value();
  }
  *out = std::move(snapshot);
  return Status::success();
}

// Rebuilding the snapshot walks every inode record and every chunk file, so it
// is cached for a moment; the page refreshes every couple of seconds anyway.
class SnapshotCache {
 public:
  explicit SnapshotCache(FileSystem& file_system, std::string data_directory)
      : file_system_(file_system), data_directory_(std::move(data_directory)) {}

  [[nodiscard]] Result<std::shared_ptr<const Snapshot>> get() {
    const auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> guard(mutex_);
      if (snapshot_ && now - built_ < kSnapshotTtl) {
        return snapshot_;
      }
    }
    auto fresh = std::make_shared<Snapshot>();
    LITEFS_RETURN_IF_ERROR(buildSnapshot(file_system_, data_directory_, fresh.get()));
    std::lock_guard<std::mutex> guard(mutex_);
    snapshot_ = fresh;
    built_ = now;
    return std::shared_ptr<const Snapshot>(std::move(fresh));
  }

 private:
  FileSystem& file_system_;
  std::string data_directory_;
  std::mutex mutex_;
  std::shared_ptr<const Snapshot> snapshot_;
  std::chrono::steady_clock::time_point built_{};
};

// --------------------------------------------------------------------------
// HTTP
// --------------------------------------------------------------------------

struct Request {
  std::string method;
  std::string path;
  std::vector<std::pair<std::string, std::string>> query;
};

struct Response {
  int status{200};
  std::string content_type{"application/json; charset=utf-8"};
  std::string body;
};

int hexValue(char digit) {
  if (digit >= '0' && digit <= '9') {
    return digit - '0';
  }
  if (digit >= 'a' && digit <= 'f') {
    return digit - 'a' + 10;
  }
  if (digit >= 'A' && digit <= 'F') {
    return digit - 'A' + 10;
  }
  return -1;
}

std::string urlDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (size_t index = 0; index < text.size(); ++index) {
    const char character = text[index];
    if (character == '+') {
      out.push_back(' ');
      continue;
    }
    if (character == '%' && index + 2 < text.size()) {
      const int high = hexValue(text[index + 1]);
      const int low = hexValue(text[index + 2]);
      if (high >= 0 && low >= 0) {
        out.push_back(static_cast<char>(high * 16 + low));
        index += 2;
        continue;
      }
    }
    out.push_back(character);
  }
  return out;
}

uint64_t parseUnsigned(std::string_view text, uint64_t fallback) {
  if (text.empty()) {
    return fallback;
  }
  uint64_t value = 0;
  for (const char character : text) {
    if (character < '0' || character > '9') {
      return fallback;
    }
    value = value * 10 + static_cast<uint64_t>(character - '0');
    if (value > (1ULL << 40)) {
      return fallback;
    }
  }
  return value;
}

std::string_view reasonPhrase(int status) {
  switch (status) {
    case 200:
      return "OK";
    case 400:
      return "Bad Request";
    case 404:
      return "Not Found";
    case 405:
      return "Method Not Allowed";
    case 500:
      return "Internal Server Error";
    case 503:
      return "Service Unavailable";
    default:
      return "Unknown";
  }
}

Response jsonError(int status, std::string_view message) {
  Response response;
  response.status = status;
  JsonWriter writer;
  writer.beginObject();
  writer.key("error");
  writer.string(message);
  writer.endObject();
  response.body = writer.take();
  return response;
}

bool readRequestHead(int fd, std::string* head) {
  char buffer[2048];
  while (head->size() < kMaxRequestBytes) {
    const ssize_t got = ::recv(fd, buffer, sizeof(buffer), 0);
    if (got <= 0) {
      return false;
    }
    head->append(buffer, static_cast<size_t>(got));
    if (head->find("\r\n\r\n") != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool parseRequest(const std::string& head, Request* request) {
  const size_t line_end = head.find("\r\n");
  if (line_end == std::string::npos) {
    return false;
  }
  const std::string_view line(head.data(), line_end);
  const size_t first = line.find(' ');
  if (first == std::string_view::npos) {
    return false;
  }
  const size_t second = line.find(' ', first + 1);
  if (second == std::string_view::npos) {
    return false;
  }
  request->method = std::string(line.substr(0, first));
  const std::string_view target = line.substr(first + 1, second - first - 1);

  const size_t mark = target.find('?');
  request->path = std::string(mark == std::string_view::npos ? target : target.substr(0, mark));
  if (mark == std::string_view::npos) {
    return true;
  }
  std::string_view query = target.substr(mark + 1);
  while (!query.empty()) {
    const size_t separator = query.find('&');
    const std::string_view pair =
        separator == std::string_view::npos ? query : query.substr(0, separator);
    const size_t equals = pair.find('=');
    if (equals == std::string_view::npos) {
      request->query.emplace_back(urlDecode(pair), std::string());
    } else {
      request->query.emplace_back(urlDecode(pair.substr(0, equals)),
                                  urlDecode(pair.substr(equals + 1)));
    }
    if (separator == std::string_view::npos) {
      break;
    }
    query.remove_prefix(separator + 1);
  }
  return true;
}

std::string queryParam(const Request& request, std::string_view name, std::string_view fallback) {
  for (const auto& entry : request.query) {
    if (entry.first == name) {
      return entry.second;
    }
  }
  return std::string(fallback);
}

void sendAll(int fd, std::string_view data) {
  size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t wrote = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (wrote <= 0) {
      return;
    }
    sent += static_cast<size_t>(wrote);
  }
}

void sendResponse(int fd, const Response& response) {
  std::string head;
  head.append("HTTP/1.1 ").append(std::to_string(response.status));
  head.push_back(' ');
  head.append(reasonPhrase(response.status)).append("\r\n");
  head.append("Content-Type: ").append(response.content_type).append("\r\n");
  head.append("Content-Length: ").append(std::to_string(response.body.size())).append("\r\n");
  head.append("Cache-Control: no-store\r\nConnection: close\r\n\r\n");
  sendAll(fd, head);
  sendAll(fd, response.body);
}

// --------------------------------------------------------------------------
// Routes
// --------------------------------------------------------------------------

class Dashboard {
 public:
  Dashboard(FileSystem& file_system, const litefs::apps::AppOptions& options)
      : file_system_(file_system),
        options_(options),
        cache_(file_system, options.data_directory),
        client_(file_system, /*io_threads=*/4) {}

  Status serve() {
    const int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0) {
      return Status::ioError(litefs::errnoMessage("socket"));
    }
    int reuse = 1;
    ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(options_.port);
    if (::inet_pton(AF_INET, options_.host.c_str(), &address.sin_addr) != 1) {
      ::close(listener);
      std::string message = "invalid --host ";
      message.append(options_.host);
      return Status::invalidArgument(std::move(message));
    }
    if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
      const Status status = Status::ioError(litefs::errnoMessage("bind"));
      ::close(listener);
      return status;
    }
    if (::listen(listener, 64) != 0) {
      const Status status = Status::ioError(litefs::errnoMessage("listen"));
      ::close(listener);
      return status;
    }

    LITEFS_LOG(Info, "dashboard on http://%s:%u (metadata %s, data %s)", options_.host.c_str(),
               static_cast<unsigned>(options_.port), options_.meta_directory.c_str(),
               options_.data_directory.c_str());

    while (g_stop == 0) {
      pollfd waiting{listener, POLLIN, 0};
      const int ready = ::poll(&waiting, 1, 200);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        const Status status = Status::ioError(litefs::errnoMessage("poll"));
        ::close(listener);
        return status;
      }
      if (ready == 0) {
        continue;
      }
      const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        continue;
      }
      if (active_.load() >= kMaxConnections) {
        sendResponse(fd, jsonError(503, "too many connections"));
        ::close(fd);
        continue;
      }
      active_.fetch_add(1);
      std::thread([this, fd] {
        handleConnection(fd);
        active_.fetch_sub(1);
      }).detach();
    }
    ::close(listener);
    return Status::success();
  }

 private:
  void handleConnection(int fd) {
    timeval timeout{};
    timeout.tv_sec = 5;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    std::string head;
    Request request;
    if (!readRequestHead(fd, &head) || !parseRequest(head, &request)) {
      sendResponse(fd, jsonError(400, "malformed request"));
      ::close(fd);
      return;
    }
    if (request.method != "GET") {
      sendResponse(fd, jsonError(405, "only GET is supported"));
      ::close(fd);
      return;
    }
    sendResponse(fd, route(request));
    ::close(fd);
  }

  [[nodiscard]] Response route(const Request& request) {
    if (request.path == "/") {
      Response response;
      response.content_type = "text/html; charset=utf-8";
      response.body = std::string(litefs::apps::kDashboardPage);
      return response;
    }
    if (request.path == "/api/summary") {
      return summary();
    }
    if (request.path == "/api/inodes") {
      return inodes(request);
    }
    if (request.path == "/api/chunks") {
      return chunks(request);
    }
    if (request.path == "/api/dir") {
      return directory(request);
    }
    if (request.path == "/api/keys") {
      return keys(request);
    }
    if (request.path == "/api/verify") {
      return verify();
    }
    return jsonError(404, "no such route");
  }

  [[nodiscard]] Response summary() {
    auto snapshot = cache_.get();
    if (!snapshot.ok()) {
      return jsonError(500, snapshot.status().message());
    }
    const Snapshot& data = *snapshot.value();

    uint64_t directories = 0;
    uint64_t regular = 0;
    uint64_t orphans = 0;
    uint64_t file_bytes = 0;
    for (const auto& inode : data.inodes) {
      if (inode.type == meta::FileType::kDirectory) {
        ++directories;
      } else if (inode.type == meta::FileType::kRegular) {
        ++regular;
      }
      if (inode.orphan) {
        ++orphans;
      }
      file_bytes += inode.size;
    }

    JsonWriter writer;
    writer.beginObject();

    writer.key("meta");
    writer.beginObject();
    writer.key("directory");
    writer.string(options_.meta_directory);
    writer.key("version");
    writer.unsignedNumber(data.version);
    writer.key("live_keys");
    writer.unsignedNumber(data.stats.live_keys);
    writer.key("commits");
    writer.unsignedNumber(data.stats.commits);
    writer.key("conflicts");
    writer.unsignedNumber(data.stats.conflicts);
    writer.key("checkpoints");
    writer.unsignedNumber(data.stats.checkpoints);
    writer.key("wal_bytes");
    writer.unsignedNumber(data.stats.wal_bytes);
    writer.endObject();

    writer.key("inodes");
    writer.beginObject();
    writer.key("total");
    writer.unsignedNumber(data.inodes.size());
    writer.key("directory");
    writer.unsignedNumber(directories);
    writer.key("regular");
    writer.unsignedNumber(regular);
    writer.key("orphans");
    writer.unsignedNumber(orphans);
    writer.key("bytes");
    writer.unsignedNumber(file_bytes);
    writer.key("truncated");
    writer.boolean(data.inodes_truncated);
    writer.endObject();

    writer.key("storage");
    writer.beginObject();
    writer.key("directory");
    writer.string(options_.data_directory);
    writer.key("chunk_size");
    writer.unsignedNumber(options_.chunk_size);
    writer.key("block_size");
    writer.unsignedNumber(options_.block_size);
    writer.key("chunks");
    writer.unsignedNumber(data.chunks.size());
    writer.key("files");
    writer.unsignedNumber(data.chunks.size());
    writer.key("logical_bytes");
    writer.unsignedNumber(data.logical_bytes);
    writer.key("physical_bytes");
    writer.unsignedNumber(data.physical_bytes);
    writer.endObject();

    writer.key("capacity");
    writer.beginObject();
    writer.key("total_bytes");
    writer.unsignedNumber(data.capacity.total_bytes);
    writer.key("free_bytes");
    writer.unsignedNumber(data.capacity.free_bytes);
    writer.endObject();

    writer.key("shards");
    writer.beginArray();
    for (const uint64_t count : data.shards) {
      writer.unsignedNumber(count);
    }
    writer.endArray();

    writer.endObject();

    Response response;
    response.body = writer.take();
    return response;
  }

  [[nodiscard]] Response inodes(const Request& request) {
    auto snapshot = cache_.get();
    if (!snapshot.ok()) {
      return jsonError(500, snapshot.status().message());
    }
    const Snapshot& data = *snapshot.value();
    const size_t limit = pageSize(request, 25);
    const size_t offset =
        std::min(size_t{parseUnsigned(queryParam(request, "offset", "0"), 0)}, data.inodes.size());

    JsonWriter writer;
    writer.beginObject();
    writer.key("items");
    writer.beginArray();
    for (size_t index = offset; index < std::min(offset + limit, data.inodes.size()); ++index) {
      const InodeRow& row = data.inodes[index];
      writer.beginObject();
      writer.key("id");
      writer.unsignedNumber(row.id);
      writer.key("type");
      writer.string(fileTypeName(row.type));
      writer.key("mode");
      writer.string(formatMode(row.mode));
      writer.key("nlink");
      writer.unsignedNumber(row.nlink);
      writer.key("size");
      writer.unsignedNumber(row.size);
      writer.key("mtime_ns");
      writer.signedNumber(row.mtime_ns);
      writer.key("orphan");
      writer.boolean(row.orphan);
      writer.endObject();
    }
    writer.endArray();
    writer.key("offset");
    writer.unsignedNumber(offset);
    writer.key("limit");
    writer.unsignedNumber(limit);
    writer.key("total");
    writer.unsignedNumber(data.inodes.size());
    writer.endObject();

    Response response;
    response.body = writer.take();
    return response;
  }

  [[nodiscard]] Response chunks(const Request& request) {
    auto snapshot = cache_.get();
    if (!snapshot.ok()) {
      return jsonError(500, snapshot.status().message());
    }
    const Snapshot& data = *snapshot.value();
    const size_t limit = pageSize(request, 25);
    const uint64_t filter = parseUnsigned(queryParam(request, "inode", ""), 0);

    std::vector<const ChunkRow*> selected;
    selected.reserve(data.chunks.size());
    for (const auto& row : data.chunks) {
      if (filter == 0 || row.inode == filter) {
        selected.push_back(&row);
      }
    }
    const size_t offset =
        std::min(size_t{parseUnsigned(queryParam(request, "offset", "0"), 0)}, selected.size());

    JsonWriter writer;
    writer.beginObject();
    writer.key("items");
    writer.beginArray();
    for (size_t index = offset; index < std::min(offset + limit, selected.size()); ++index) {
      const ChunkRow& row = *selected[index];
      writer.beginObject();
      writer.key("id");
      writer.string(row.id.toHex());
      writer.key("inode");
      writer.unsignedNumber(row.inode);
      writer.key("index");
      writer.unsignedNumber(row.index);
      writer.key("length");
      writer.unsignedNumber(row.length);
      writer.key("capacity");
      writer.unsignedNumber(row.capacity);
      writer.key("physical");
      writer.unsignedNumber(row.physical);
      writer.key("shard");
      writer.string(row.shard);
      writer.endObject();
    }
    writer.endArray();
    writer.key("offset");
    writer.unsignedNumber(offset);
    writer.key("limit");
    writer.unsignedNumber(limit);
    writer.key("total");
    writer.unsignedNumber(selected.size());
    writer.endObject();

    Response response;
    response.body = writer.take();
    return response;
  }

  [[nodiscard]] Response directory(const Request& request) {
    const std::string path = queryParam(request, "path", "/");
    auto entries = client_.readdir(path);
    if (!entries.ok()) {
      return jsonError(200, entries.status().message());
    }

    JsonWriter writer;
    writer.beginObject();
    writer.key("path");
    writer.string(path);
    writer.key("entries");
    writer.beginArray();
    for (const auto& entry : entries.value()) {
      writer.beginObject();
      writer.key("name");
      writer.string(entry.name);
      writer.key("ino");
      writer.unsignedNumber(entry.ino);
      writer.key("type");
      writer.string(fileTypeName(entry.type));
      writer.endObject();
    }
    writer.endArray();
    writer.endObject();

    Response response;
    response.body = writer.take();
    return response;
  }

  [[nodiscard]] Response keys(const Request& request) {
    const std::string prefix = queryParam(request, "prefix", "INOD");
    if (prefix != meta::kInodePrefix && prefix != meta::kDirEntryPrefix &&
        prefix != meta::kSuperPrefix) {
      return jsonError(400, "prefix must be INOD, DENT or SUPR");
    }
    const size_t limit =
        std::min(size_t{parseUnsigned(queryParam(request, "limit", "25"), 25)}, kMaxKeyLimit);

    auto txn_result = file_system_.store().begin(/*read_only=*/true);
    if (!txn_result.ok()) {
      return jsonError(500, txn_result.status().message());
    }
    auto txn = std::move(txn_result).value();

    std::string end(prefix);
    if (!litefs::incrementBytes(end)) {
      end.append(1, '\xff');
    }
    auto records = txn->scan(prefix, end, limit, /*snapshot=*/true);
    if (!records.ok()) {
      return jsonError(500, records.status().message());
    }

    JsonWriter writer;
    writer.beginObject();
    writer.key("items");
    writer.beginArray();
    for (const auto& record : records.value()) {
      std::string text;
      std::string decoded;
      describeKey(record.key, record.value, &text, &decoded);
      writer.beginObject();
      writer.key("key_text");
      writer.string(text);
      writer.key("key_hex");
      writer.string(toHex(record.key));
      writer.key("value_bytes");
      writer.unsignedNumber(record.value.size());
      writer.key("decoded");
      writer.string(decoded);
      writer.endObject();
    }
    writer.endArray();
    writer.endObject();

    Response response;
    response.body = writer.take();
    return response;
  }

  [[nodiscard]] Response verify() {
    const auto started = std::chrono::steady_clock::now();
    auto listed = file_system_.chunkStore().listChunks();
    if (!listed.ok()) {
      return jsonError(500, listed.status().message());
    }

    uint64_t checked = 0;
    uint64_t failed = 0;
    std::vector<std::pair<std::string, std::string>> failures;
    for (const auto& chunk : listed.value()) {
      ++checked;
      const Status status = file_system_.chunkStore().verifyChunk(chunk);
      if (!status.ok()) {
        ++failed;
        if (failures.size() < kMaxFailures) {
          failures.emplace_back(chunk.toHex(), status.message());
        }
      }
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);

    JsonWriter writer;
    writer.beginObject();
    writer.key("checked");
    writer.unsignedNumber(checked);
    writer.key("failed");
    writer.unsignedNumber(failed);
    writer.key("elapsed_ms");
    writer.unsignedNumber(static_cast<uint64_t>(elapsed.count()));
    writer.key("failures");
    writer.beginArray();
    for (const auto& failure : failures) {
      writer.beginObject();
      writer.key("id");
      writer.string(failure.first);
      writer.key("error");
      writer.string(failure.second);
      writer.endObject();
    }
    writer.endArray();
    writer.endObject();

    Response response;
    response.body = writer.take();
    return response;
  }

  [[nodiscard]] static size_t pageSize(const Request& request, size_t fallback) {
    const uint64_t requested = parseUnsigned(queryParam(request, "limit", ""), fallback);
    return static_cast<size_t>(std::min<uint64_t>(std::max<uint64_t>(requested, 1), kMaxPageSize));
  }

  FileSystem& file_system_;
  litefs::apps::AppOptions options_;
  SnapshotCache cache_;
  litefs::usr::Client client_;
  std::atomic<int> active_{0};
};

void printUsage() {
  std::fputs(
      "usage: litefs_dashboard --meta DIR --data DIR [options]\n"
      "\n"
      "Serves a single page that observes the metadata plane (transactional\n"
      "key/value store) and the storage plane (chunk files) of a file system.\n"
      "\n"
      "options:\n"
      "  --host ADDR            address to bind, default 127.0.0.1\n"
      "  --port PORT            port to bind, default 8080\n",
      stderr);
  std::fputs(litefs::apps::commonUsage().c_str(), stderr);
}

}  // namespace

int main(int argc, char** argv) {
  litefs::apps::AppOptions options;
  std::string error;
  if (!litefs::apps::parseOptions(argc, argv, &options, &error)) {
    std::fprintf(stderr, "litefs_dashboard: %s\n", error.c_str());
    printUsage();
    return 2;
  }
  if (options.help) {
    printUsage();
    return 0;
  }
  if (options.meta_directory.empty() || options.data_directory.empty()) {
    printUsage();
    return 2;
  }
  litefs::setLogLevel(options.verbose ? litefs::LogLevel::kDebug : litefs::LogLevel::kInfo);

  auto file_system = FileSystem::open(litefs::apps::fileSystemOptions(options));
  if (!file_system.ok()) {
    std::fprintf(stderr, "litefs_dashboard: cannot open the file system: %s\n",
                 file_system.status().toString().c_str());
    return 1;
  }

  std::signal(SIGPIPE, SIG_IGN);
  std::signal(SIGINT, onSignal);
  std::signal(SIGTERM, onSignal);

  Dashboard dashboard(*file_system.value(), options);
  const Status status = dashboard.serve();
  if (!status.ok()) {
    std::fprintf(stderr, "litefs_dashboard: %s\n", status.toString().c_str());
    return 1;
  }
  return 0;
}
