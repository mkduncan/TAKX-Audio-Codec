#pragma once
// Experiment only: integer settings from the environment, read once.
#include <cstdlib>
#define RX(NAME, DEF)                                                                                                  \
    ([]() noexcept -> int {                                                                                            \
        static int const v = []() {                                                                                    \
            const char *e = std::getenv("RX_" #NAME);                                                                  \
            return (e != nullptr && *e != 0) ? std::atoi(e) : (DEF);                                                   \
        }();                                                                                                           \
        return v;                                                                                                      \
    }())
