// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "src/render/sw/sw_thread_pool.hpp"

namespace skity {

SWThreadPool* SWThreadPool::Get() {
  // Deliberately leaked: the workers must never be joined from a static
  // destructor (joining joinable std::thread members at exit terminates).
  static SWThreadPool* instance = new SWThreadPool();
  return instance;
}

void SWThreadPool::RunJobs(uint32_t count, uint32_t worker_count,
                           const JobFn& job) {
  if (count == 0) {
    return;
  }
  if (count == 1 || worker_count <= 1) {
    for (uint32_t i = 0; i < count; i++) {
      job(i);
    }
    return;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureWorkers(worker_count, count);
    job_fn_ = &job;
    next_job_ = 1;  // job 0 runs inline on the calling thread
    job_count_ = count;
    busy_workers_ = 0;
    job_cv_.notify_all();
  }

  job(0);  // the calling thread participates

  {
    std::unique_lock<std::mutex> lock(mutex_);
    done_cv_.wait(
        lock, [this] { return busy_workers_ == 0 && next_job_ >= job_count_; });
    job_fn_ = nullptr;
  }
}

void SWThreadPool::EnsureWorkers(uint32_t worker_count, uint32_t job_count) {
  // One worker per extra thread beyond the calling thread; never more than
  // jobs-1 (the last job would starve a worker).
  uint32_t wanted = worker_count - 1;
  if (wanted > job_count - 1) {
    wanted = job_count - 1;
  }
  while (workers_.size() < wanted) {
    workers_.emplace_back([this] { WorkerLoop(); });
  }
}

void SWThreadPool::WorkerLoop() {
  for (;;) {
    uint32_t index;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      job_cv_.wait(lock, [this] {
        return job_fn_ != nullptr && next_job_ < job_count_;
      });
      index = next_job_++;
      busy_workers_++;
    }

    (*job_fn_)(index);

    {
      std::lock_guard<std::mutex> lock(mutex_);
      busy_workers_--;
      // Wake the caller when the batch is fully drained (all jobs taken and
      // none running), and also mid-batch so it can re-check its predicate.
      done_cv_.notify_all();
    }
  }
}

}  // namespace skity
