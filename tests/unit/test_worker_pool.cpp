// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/worker_pool.hpp"
#include "test_harness.hpp"

#include <cstddef>
#include <future>
#include <vector>

// A limit on the address space would stop the sanitizers themselves.
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(memory_sanitizer) || __has_feature(thread_sanitizer)
#define TAKX_TEST_SANITIZED 1
#endif
#endif
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) &&                           \
    !defined(TAKX_TEST_SANITIZED)
#define TAKX_TEST_THREAD_LIMIT 1
#include <fstream>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

    bool all_tasks_run(takx::WorkerPool &pool) {
        std::vector<std::future<int>> results;
        results.reserve(1000);
        for (int i = 0; i < 1000; ++i) results.push_back(pool.submit([](int n) { return n * n; }, i));
        for (int i = 0; i < 1000; ++i) {
            if (results[static_cast<size_t>(i)].get() != i * i) return false;
        }
        return true;
    }

#ifdef TAKX_TEST_THREAD_LIMIT
    // 0: a pool of `wanted` threads got fewer of them and ran all tasks, with `spare` more bytes of address space.
    int pool_with_little_memory(size_t wanted, size_t spare) {
        pid_t const child = ::fork();
        if (child == 0) {
            ::alarm(20);
            int code = 1;
            try {
                size_t pages = 0;
                std::ifstream("/proc/self/statm") >> pages;
                rlimit limit{};
                limit.rlim_cur = limit.rlim_max = pages * static_cast<size_t>(::sysconf(_SC_PAGESIZE)) + spare;
                if (pages == 0 || ::setrlimit(RLIMIT_AS, &limit) != 0) ::_exit(2);
                takx::WorkerPool pool(wanted);
                bool const fewer = pool.worker_count() < wanted;
                code = !fewer ? 3 : all_tasks_run(pool) ? 0 : 4;
            } catch (...) {
                code = 5;
            }
            ::_exit(code);
        }
        int status = -1;
        if (child < 0 || ::waitpid(child, &status, 0) != child) return -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1000 + WTERMSIG(status);
    }
#endif

} // namespace

TEST_CASE("worker_pool_goes_on_with_fewer_threads") {
    for (size_t const n : {0u, 1u, 4u}) {
        takx::WorkerPool pool(n);
        CHECK_EQ(pool.worker_count(), n);
        CHECK(all_tasks_run(pool));
    }
#ifdef TAKX_TEST_THREAD_LIMIT
    // The stack of a thread takes 8 MiB of addresses. When one could not be started, the pool waited for ever for
    // those that ran, or ended the process.
    CHECK_EQ(pool_with_little_memory(1024, size_t{40} << 20), 0);
    CHECK_EQ(pool_with_little_memory(256, size_t{2} << 20), 0);
#endif
}
