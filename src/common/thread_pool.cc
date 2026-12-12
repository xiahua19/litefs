#include "litefs/common/thread_pool.h"

namespace litefs {

ThreadPool::ThreadPool(size_t thread_count) {
  const size_t count = thread_count == 0 ? 1 : thread_count;
  workers_.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    workers_.emplace_back([this] { workerLoop(); });
  }
}

ThreadPool::~ThreadPool() {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    stopping_ = true;
  }
  cv_.notify_all();
  for (auto& worker : workers_) {
    worker.join();
  }
}

void ThreadPool::drain(const std::shared_ptr<Job>& job) {
  // A worker may pick this job up long after the caller returned, so it must
  // never touch `fn` once the job is closed.
  while (!job->closed.load(std::memory_order_acquire)) {
    const size_t index = job->next.fetch_add(1, std::memory_order_relaxed);
    if (index >= job->count) {
      return;
    }
    (*job->fn)(index);
    if (job->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      std::lock_guard<std::mutex> guard(job->done_mutex);
      job->done_cv.notify_all();
    }
  }
}

void ThreadPool::workerLoop() {
  while (true) {
    std::shared_ptr<Job> job;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        return;
      }
      job = std::move(queue_.front());
      queue_.pop_front();
    }
    drain(job);
  }
}

void ThreadPool::parallelFor(size_t count, const std::function<void(size_t)>& fn) {
  if (count == 0) {
    return;
  }
  if (count == 1 || workers_.size() <= 1) {
    for (size_t i = 0; i < count; ++i) {
      fn(i);
    }
    return;
  }

  auto job = std::make_shared<Job>();
  job->fn = &fn;
  job->count = count;
  job->remaining.store(count, std::memory_order_relaxed);

  {
    std::lock_guard<std::mutex> guard(mutex_);
    // Every worker plus the caller may participate.
    for (size_t i = 0; i < workers_.size(); ++i) {
      queue_.push_back(job);
    }
  }
  cv_.notify_all();
  drain(job);

  {
    std::unique_lock<std::mutex> lock(job->done_mutex);
    job->done_cv.wait(lock, [&job] { return job->remaining.load(std::memory_order_acquire) == 0; });
  }
  // Every invocation has returned, so no participant can still be inside fn.
  job->closed.store(true, std::memory_order_release);
}

}  // namespace litefs
