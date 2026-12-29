#pragma once

#ifndef __EMSCRIPTEN__
#include <algorithm>
#include <array>
#include <cstdlib>
#include <exception>
#include <functional>
#include <semaphore>
#include <system_error>
#include <thread>

namespace imperivm::platform {

// One synchronous batch at a time. Workers borrow the callback until the
// caller joins the batch, including when one of its slices throws.
class SimulationWorkers {
 public:
  explicit SimulationWorkers(unsigned requested) {
    if (const char* value = std::getenv("IMPERIVM_THREADS")) {
      if (value[0] >= '1' && value[0] <= '4' && value[1] == 0) requested = value[0] - '0';
    }
    lanes_ = std::clamp(requested, 1u, 4u);
  }

  using Task = std::function<void()>;
  using Range = std::function<void(std::size_t, std::size_t)>;

  void plan(const Task& planning, const Task& production) {
    if (lanes_ == 1) {
      planning();
      production();
      return;
    }
    if (!start(2)) {
      planning();
      production();
      return;
    }
    run(2, 2, [&](std::size_t first, std::size_t) {
      if (first == 0) production();
      else planning();
    });
  }

  void split(std::size_t size, const Range& range) {
    (void)start(lanes_);
    run(size, lanes_, range);
  }

 private:
  struct Worker {
    std::binary_semaphore ready{0};
    std::binary_semaphore done{0};
    std::thread thread;
    const Range* task = nullptr;
    std::size_t first = 0;
    std::size_t last = 0;
    std::exception_ptr error;

    ~Worker() {
      if (!thread.joinable()) return;
      task = nullptr;
      ready.release();
      thread.join();
    }

    void loop() {
      for (;;) {
        ready.acquire();
        if (task == nullptr) return;
        try {
          (*task)(first, last);
        } catch (...) {
          error = std::current_exception();
        }
        done.release();
      }
    }
  };

  bool start(unsigned lanes) {
    for (unsigned i = 1; i < lanes; ++i) {
      auto& worker = workers_[i - 1];
      if (!worker.thread.joinable()) {
        try {
          worker.thread = std::thread(&Worker::loop, &worker);
        } catch (const std::system_error&) {
          lanes_ = 1;
          return false;
        }
      }
    }
    return true;
  }

  void run(std::size_t size, unsigned lanes, const Range& range) {
    if (lanes == 1) {
      range(0, size);
      return;
    }
    for (unsigned i = 1; i < lanes; ++i) {
      auto& worker = workers_[i - 1];
      worker.first = size * i / lanes;
      worker.last = size * (i + 1) / lanes;
      worker.task = &range;
      worker.error = nullptr;
      worker.ready.release();
    }
    std::exception_ptr error;
    try {
      range(0, size / lanes);
    } catch (...) {
      error = std::current_exception();
    }
    for (unsigned i = 1; i < lanes; ++i) {
      auto& worker = workers_[i - 1];
      worker.done.acquire();
      if (!error) error = worker.error;
    }
    if (error) std::rethrow_exception(error);
  }

  unsigned lanes_;
  std::array<Worker, 3> workers_;
};

}  // namespace imperivm::platform
#endif
