// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "test_harness.hpp"

#include <iostream>

int main() {
    const auto &tests = takx_test::registry();
    int passed = 0;
    int failed = 0;

    for (const auto &tc : tests) {
        try {
            tc.fn();
            ++passed;
            std::cout << "  [PASS] " << tc.name << "\n";
        } catch (const std::exception &ex) {
            ++failed;
            std::cerr << "  [FAIL] " << tc.name << ": " << ex.what() << "\n";
        } catch (...) {
            ++failed;
            std::cerr << "  [FAIL] " << tc.name << ": unknown non-std exception\n";
        }
    }

    int const total = passed + failed;
    std::cout << "SUMMARY [cpp_unit_tests]: PASS=" << passed << ", FAIL=" << failed << ", TOTAL=" << total << "\n";
    return (failed == 0 && total > 0) ? 0 : 1;
}
