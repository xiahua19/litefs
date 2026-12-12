// A small fixed-size thread pool with a blocking parallel-for primitive.  Used
// to spread multi-chunk reads and writes across cores.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace litefs {

class ThreadPool {
 public:
  explicit ThreadPool(size_t thread_count);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  // Runs fn(0) .. fn(count - 1), possibly concurrently, and returns when all
  // invocations have finished.  Safe to call from several threads at once.
  void parallelFor(size_t count, const std::function<void(size_t)>& fn);

  [[nodiscard]] size_t threadCount() const noexcept { return workers_.size(); }

 private:
  struct Job {
    const std::function<void(size_t)>* fn{nullptr};
    size_t count{0};
    std::atomic<size_t> next{0};
    std::atomic<size_t> remaining{0};
    // Set once every invocation has finished; from then on `fn` may be gone.
    std::atomic<bool> closed{false};
    std::mutex done_mutex;
    std::condition_variable done_cv;
  };

  void workerLoop();
  static void drain(const std::shared_ptr<Job>& job);

  std::vector<std::thread> workers_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::shared_ptr<Job>> queue_;
  bool stopping_{false};
};

}  // namespace litefs
