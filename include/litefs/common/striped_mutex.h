// A fixed array of mutexes used to serialize operations on a hashed key
// (inode id, chunk id, ...) without a global lock.
#pragma once

#include <array>
#include <cstddef>
#include <mutex>
#include <shared_mutex>

namespace litefs {

template<size_t StripeCount = 1024>
class StripedMutex {
 public:
  [[nodiscard]] std::mutex& stripe(size_t hash) noexcept { return mutexes_[hash % StripeCount]; }

  [[nodiscard]] std::unique_lock<std::mutex> lock(size_t hash) {
    return std::unique_lock<std::mutex>(stripe(hash));
  }

 private:
  std::array<std::mutex, StripeCount> mutexes_;
};

// Readers share a stripe, writers exclude everyone.  Used for chunk data,
// where concurrent reads of one chunk are common and must not observe a
// half-written block.
template<size_t StripeCount = 1024>
class StripedSharedMutex {
 public:
  [[nodiscard]] std::shared_mutex& stripe(size_t hash) noexcept {
    return mutexes_[hash % StripeCount];
  }

  [[nodiscard]] std::shared_lock<std::shared_mutex> lockShared(size_t hash) {
    return std::shared_lock<std::shared_mutex>(stripe(hash));
  }

  [[nodiscard]] std::unique_lock<std::shared_mutex> lockExclusive(size_t hash) {
    return std::unique_lock<std::shared_mutex>(stripe(hash));
  }

 private:
  std::array<std::shared_mutex, StripeCount> mutexes_;
};

}  // namespace litefs
