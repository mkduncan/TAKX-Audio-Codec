// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_WORKER_POOL_HPP
#define TAKX_WORKER_POOL_HPP

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace takx {

    /**
     * @brief Persistent bounded-queue worker pool for parallel frame processing.
     * Eliminates per-frame thread creation overhead, enforces bounded memory
     * via backpressure, propagates task exceptions cleanly via std::future,
     * and tears down deterministically on destruction.
     */
    class WorkerPool {
      public:
        explicit WorkerPool(size_t num_workers, size_t max_queue_size = 0)
            : max_queue_(max_queue_size > 0 ? max_queue_size : (num_workers * 2u + 2u)) {
            if (num_workers == 0) return;
            workers_.reserve(num_workers);
            for (size_t i = 0; i < num_workers; ++i) {
                try {
                    workers_.emplace_back([this]() { worker_loop(); });
                } catch (const std::exception &) {
                    break; // no thread or memory left: go on with those that run, or without any
                }
            }
        }

        WorkerPool(const WorkerPool &) = delete;
        WorkerPool &operator=(const WorkerPool &) = delete;
        WorkerPool(WorkerPool &&) = delete;
        WorkerPool &operator=(WorkerPool &&) = delete;

        ~WorkerPool() { shutdown(); }

        [[nodiscard]] size_t worker_count() const noexcept { return workers_.size(); }

        template <typename F, typename... Args>
        auto submit(F &&fn, Args &&...args) -> std::future<std::invoke_result_t<F, Args...>> {
            using ReturnT = std::invoke_result_t<F, Args...>;
            auto task = std::make_shared<std::packaged_task<ReturnT()>>(
                [f = std::forward<F>(fn), tup = std::make_tuple(std::forward<Args>(args)...)]() mutable -> ReturnT {
                    return std::apply(std::move(f), std::move(tup));
                });
            std::future<ReturnT> fut = task->get_future();

            if (workers_.empty()) {
                (*task)();
                return fut;
            }

            {
                std::unique_lock<std::mutex> lock(mtx_);
                cv_space_.wait(lock, [this]() { return stopping_ || queue_.size() < max_queue_; });
                if (stopping_) {
                    throw std::runtime_error("Cannot submit task to stopped WorkerPool");
                }
                // A copy: when there is no memory for it here, `fut` is destroyed before the task. A task whose future
                // is still there gives it an exception, which takes memory too, and a destructor ends the program then.
                queue_.emplace_back([task]() { (*task)(); });
            }
            cv_work_.notify_one();
            return fut;
        }

        void shutdown() noexcept {
            {
                std::lock_guard<std::mutex> lock(mtx_);
                if (stopping_) return;
                stopping_ = true;
            }
            cv_work_.notify_all();
            cv_space_.notify_all();
            for (auto &t : workers_) {
                if (t.joinable()) t.join();
            }
            workers_.clear();
        }

      private:
        void worker_loop() {
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock<std::mutex> lock(mtx_);
                    cv_work_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
                    if (stopping_ && queue_.empty()) return;
                    job = std::move(queue_.front());
                    queue_.pop_front();
                }
                cv_space_.notify_one();
                job();
            }
        }

        size_t max_queue_ = 4;
        std::vector<std::thread> workers_;
        std::deque<std::function<void()>> queue_;
        std::mutex mtx_;
        std::condition_variable cv_work_;
        std::condition_variable cv_space_;
        bool stopping_ = false;
    };

} // namespace takx

#endif // TAKX_WORKER_POOL_HPP
