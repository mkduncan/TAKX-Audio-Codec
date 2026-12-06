// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 mkduncan
// Original TAKX Audio Codec extension (no upstream counterpart in Snesnopic/takdecomp)
#ifndef TAK_ENCODER_WORKER_POOL_HPP
#define TAK_ENCODER_WORKER_POOL_HPP

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace takenc {

    /**
     * @brief Persistent bounded-queue worker pool for parallel frame encoding.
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
                workers_.emplace_back([this]() { worker_loop(); });
            }
        }

        WorkerPool(const WorkerPool &) = delete;
        WorkerPool &operator=(const WorkerPool &) = delete;
        WorkerPool(WorkerPool &&) = delete;
        WorkerPool &operator=(WorkerPool &&) = delete;

        ~WorkerPool() {
            shutdown();
        }

        [[nodiscard]] size_t worker_count() const noexcept {
            return workers_.size();
        }

        template <typename F, typename... Args>
        auto submit(F &&fn, Args &&...args) -> std::future<std::invoke_result_t<F, Args...>> {
            using ReturnT = std::invoke_result_t<F, Args...>;
            auto task = std::make_shared<std::packaged_task<ReturnT()>>(
                [f = std::forward<F>(fn),
                 tup = std::make_tuple(std::forward<Args>(args)...)]() mutable -> ReturnT {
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
                queue_.emplace_back([t = std::move(task)]() { (*t)(); });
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

} // namespace takenc

#endif // TAK_ENCODER_WORKER_POOL_HPP
