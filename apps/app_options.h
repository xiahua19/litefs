// Command-line handling shared by the litefs binaries.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "litefs/vfs/file_system.h"

namespace litefs::apps {

struct AppOptions {
  std::string meta_directory;
  std::string data_directory;
  std::string mountpoint;
  uint32_t chunk_size{1U << 20};
  uint32_t block_size{64U << 10};
  size_t io_threads{8};
  size_t worker_threads{8};
  bool sync_metadata{true};
  bool allow_other{false};
  bool default_permissions{false};
  bool verbose{false};
  bool help{false};
  // Used by litefs_dashboard only.
  std::string host{"127.0.0.1"};
  uint16_t port{8080};
  std::vector<std::string> positional;
};

// Parses a byte count with an optional K/M/G suffix.
inline bool parseSize(std::string_view text, uint64_t* out) {
  if (text.empty()) {
    return false;
  }
  uint64_t value = 0;
  size_t index = 0;
  while (index < text.size() && text[index] >= '0' && text[index] <= '9') {
    value = value * 10 + static_cast<uint64_t>(text[index] - '0');
    ++index;
  }
  if (index == 0) {
    return false;
  }
  uint64_t scale = 1;
  if (index < text.size()) {
    switch (text[index]) {
      case 'k':
      case 'K':
        scale = 1ULL << 10;
        break;
      case 'm':
      case 'M':
        scale = 1ULL << 20;
        break;
      case 'g':
      case 'G':
        scale = 1ULL << 30;
        break;
      default:
        return false;
    }
    if (index + 1 != text.size()) {
      return false;
    }
  }
  *out = value * scale;
  return true;
}

inline bool parseCount(std::string_view text, size_t* out) {
  uint64_t value = 0;
  if (!parseSize(text, &value) || value == 0 || value > 4096) {
    return false;
  }
  *out = static_cast<size_t>(value);
  return true;
}

// Parses the arguments shared by every binary.  Unknown options and missing
// values are reported through `error`.
inline bool parseOptions(int argc, char** argv, AppOptions* options, std::string* error) {
  for (int index = 1; index < argc; ++index) {
    const std::string_view arg = argv[index];
    std::string text;
    const auto value = [&]() {
      if (index + 1 >= argc) {
        *error = "missing value for " + std::string(arg);
        return false;
      }
      text = argv[++index];
      return true;
    };

    if (arg == "--help" || arg == "-h") {
      options->help = true;
    } else if (arg == "--meta") {
      if (!value()) {
        return false;
      }
      options->meta_directory = text;
    } else if (arg == "--data") {
      if (!value()) {
        return false;
      }
      options->data_directory = text;
    } else if (arg == "--mount") {
      if (!value()) {
        return false;
      }
      options->mountpoint = text;
    } else if (arg == "--chunk-size") {
      uint64_t size = 0;
      if (!value() || !parseSize(text, &size) || size == 0 || size > (1ULL << 32) - 1) {
        *error = "invalid --chunk-size";
        return false;
      }
      options->chunk_size = static_cast<uint32_t>(size);
    } else if (arg == "--block-size") {
      uint64_t size = 0;
      if (!value() || !parseSize(text, &size) || size == 0 || size > (1ULL << 32) - 1) {
        *error = "invalid --block-size";
        return false;
      }
      options->block_size = static_cast<uint32_t>(size);
    } else if (arg == "--io-threads") {
      if (!value() || !parseCount(text, &options->io_threads)) {
        *error = "invalid --io-threads";
        return false;
      }
    } else if (arg == "--threads") {
      if (!value() || !parseCount(text, &options->worker_threads)) {
        *error = "invalid --threads";
        return false;
      }
    } else if (arg == "--no-sync") {
      options->sync_metadata = false;
    } else if (arg == "--allow-other") {
      options->allow_other = true;
    } else if (arg == "--default-permissions") {
      options->default_permissions = true;
    } else if (arg == "--host") {
      if (!value() || text.empty()) {
        *error = "invalid --host";
        return false;
      }
      options->host = text;
    } else if (arg == "--port") {
      uint64_t number = 0;
      if (!value() || !parseSize(text, &number) || number == 0 || number > 65535) {
        *error = "invalid --port";
        return false;
      }
      options->port = static_cast<uint16_t>(number);
    } else if (arg == "--verbose" || arg == "-v") {
      options->verbose = true;
    } else if (arg.size() > 1 && arg.front() == '-') {
      *error = "unknown option " + std::string(arg);
      return false;
    } else {
      options->positional.emplace_back(arg);
    }
  }
  return true;
}

inline vfs::FileSystemOptions fileSystemOptions(const AppOptions& options) {
  vfs::FileSystemOptions result;
  result.meta_directory = options.meta_directory;
  result.data_directory = options.data_directory;
  result.chunk_size = options.chunk_size;
  result.block_size = options.block_size;
  result.sync_metadata = options.sync_metadata;
  result.io_threads = options.io_threads;
  return result;
}

inline std::string commonUsage() {
  return "  --meta DIR             metadata (key/value store) directory\n"
         "  --data DIR             chunk storage directory\n"
         "  --chunk-size SIZE      chunk size, default 1M\n"
         "  --block-size SIZE      checksummed block size, default 64K\n"
         "  --io-threads N         threads used to fan out chunk IO, default 8\n"
         "  --no-sync              do not fsync the metadata log on every commit\n"
         "  --verbose              log at debug level\n";
}

}  // namespace litefs::apps
