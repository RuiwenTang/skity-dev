// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_RENDER_SW_SW_THREAD_POOL_HPP
#define SRC_RENDER_SW_SW_THREAD_POOL_HPP

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace skity {

// Process-wide fork-join pool for the software renderer's band parallelism.
// Jobs are synchronous: the caller submits a batch, one job runs inline on
// the calling thread (no dispatch round-trip for the first job), the rest are
// picked up by lazily started workers, and RunJobs returns once every job is
// done. Workers are spawned on demand up to the thread count reported by
// SWContext::Get()->ThreadCount(), so SetThreadCount affects subsequent
// batches without pool teardown.
//
// The pool owns no per-job state and callers must not rely on job ordering;
// band jobs write disjoint device rows by construction.
class SWThreadPool {
 public:
  static SWThreadPool* Get();

  using JobFn = std::function<void(uint32_t)>;

  // Runs count jobs, executing exactly one of them inline on the calling
  // thread. With worker_count <= 1 (or count <= 1) everything runs inline
  // and no worker is started.
  void RunJobs(uint32_t count, uint32_t worker_count, const JobFn& job);

 private:
  SWThreadPool() = default;

  void EnsureWorkers(uint32_t worker_count, uint32_t job_count);
  void WorkerLoop();

  std::mutex mutex_;
  std::condition_variable job_cv_;
  std::condition_variable done_cv_;
  const JobFn* job_fn_ = nullptr;
  uint32_t next_job_ = 0;
  uint32_t job_count_ = 0;
  uint32_t busy_workers_ = 0;
  std::vector<std::thread> workers_;
};

}  // namespace skity

#endif  // SRC_RENDER_SW_SW_THREAD_POOL_HPP
