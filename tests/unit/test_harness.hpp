// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_UNIT_TEST_HARNESS_HPP
#define TAKX_UNIT_TEST_HARNESS_HPP

#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace takx_test {

    struct TestCase {
        const char *name;
        void (*fn)();
    };

    inline std::vector<TestCase> &registry() {
        static std::vector<TestCase> tests;
        return tests;
    }

    struct Registrar {
        Registrar(const char *name, void (*fn)()) noexcept {
            try {
                registry().push_back({name, fn});
            } catch (...) {
                std::terminate();
            }
        }
    };

    template <typename T> inline void format_val(std::ostringstream &oss, const T &v) {
        if constexpr (std::is_same_v<T, uint8_t> || std::is_same_v<T, int8_t>) {
            oss << static_cast<int>(v);
        } else {
            oss << v;
        }
    }

    struct AssertionFailure final : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    [[noreturn]] inline void fail_check(const char *expr, const char *file, int line, const std::string &detail = {}) {
        std::ostringstream oss;
        oss << file << ":" << line << ": assertion failed: " << expr;
        if (!detail.empty()) {
            oss << " (" << detail << ")";
        }
        throw AssertionFailure(oss.str());
    }

} // namespace takx_test

#define TAKX_TEST_CONCAT_IMPL(a, b) a##b
#define TAKX_TEST_CONCAT(a, b) TAKX_TEST_CONCAT_IMPL(a, b)

#define TEST_CASE(test_name)                                                                                           \
    static void TAKX_TEST_CONCAT(takx_test_fn_, __LINE__)();                                                           \
    static const takx_test::Registrar TAKX_TEST_CONCAT(takx_test_reg_, __LINE__)(                                      \
        test_name, &TAKX_TEST_CONCAT(takx_test_fn_, __LINE__));                                                        \
    static void TAKX_TEST_CONCAT(takx_test_fn_, __LINE__)()

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            takx_test::fail_check(#cond, __FILE__, __LINE__);                                                          \
        }                                                                                                              \
    } while (false)

#define CHECK_EQ(lhs, rhs)                                                                                             \
    do {                                                                                                               \
        const auto takx_lhs_ = (lhs);                                                                                  \
        const auto takx_rhs_ = (rhs);                                                                                  \
        if (!(takx_lhs_ == takx_rhs_)) {                                                                               \
            std::ostringstream takx_oss_;                                                                              \
            takx_oss_ << "got ";                                                                                       \
            takx_test::format_val(takx_oss_, takx_lhs_);                                                               \
            takx_oss_ << ", expected ";                                                                                \
            takx_test::format_val(takx_oss_, takx_rhs_);                                                               \
            takx_test::fail_check(#lhs " == " #rhs, __FILE__, __LINE__, takx_oss_.str());                              \
        }                                                                                                              \
    } while (false)

#define CHECK_THROWS(stmt)                                                                                             \
    do {                                                                                                               \
        bool takx_threw_ = false;                                                                                      \
        try {                                                                                                          \
            stmt;                                                                                                      \
        } catch (const std::exception &) {                                                                             \
            takx_threw_ = true;                                                                                        \
        }                                                                                                              \
        if (!takx_threw_) {                                                                                            \
            takx_test::fail_check("expected exception from: " #stmt, __FILE__, __LINE__);                              \
        }                                                                                                              \
    } while (false)

#define CHECK_THROWS_CONTAINS(stmt, expected_substr)                                                                   \
    do {                                                                                                               \
        bool takx_threw_ = false;                                                                                      \
        std::string takx_msg_;                                                                                         \
        try {                                                                                                          \
            stmt;                                                                                                      \
        } catch (const std::exception &takx_ex_) {                                                                     \
            takx_threw_ = true;                                                                                        \
            takx_msg_ = takx_ex_.what();                                                                               \
        }                                                                                                              \
        if (!takx_threw_) {                                                                                            \
            takx_test::fail_check("expected exception from: " #stmt, __FILE__, __LINE__);                              \
        }                                                                                                              \
        if (takx_msg_.find(expected_substr) == std::string::npos) {                                                    \
            takx_test::fail_check("exception message mismatch for: " #stmt, __FILE__, __LINE__,                        \
                                  "got '" + takx_msg_ + "', expected substring '" + std::string(expected_substr) +     \
                                      "'");                                                                            \
        }                                                                                                              \
    } while (false)

#endif // TAKX_UNIT_TEST_HARNESS_HPP
