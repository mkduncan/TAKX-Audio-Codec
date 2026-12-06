// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 mkduncan
// Original TAKX Audio Codec extension (no upstream counterpart in Snesnopic/takdecomp)
#ifndef TAK_DECODER_TRACE_HPP
#define TAK_DECODER_TRACE_HPP

// Opt-in trace of the coding decisions read from a stream, with the exact
// number of bits each decision costs. Enabled only when the environment
// variable TAK_TRACE is set: when it is unset nothing is printed and the only
// cost is one cached getenv at first use. The line format is consumed by
// research/trace_bits.py, so keep it stable.
#include <cstdio>
#include <cstdlib>
#include "tak_decoder/bitstream.hpp"

namespace takdecomp::trace {
    inline bool on() {
        static bool const enabled = []() {
#ifdef _WIN32
            char *buf = nullptr;
            size_t len = 0;
            bool const set = (_dupenv_s(&buf, &len, "TAK_TRACE") == 0) && (buf != nullptr);
            std::free(buf);
            return set;
#else
            return std::getenv("TAK_TRACE") != nullptr;
#endif
        }();
        return enabled;
    }

    // Absolute bit position inside the current frame.
    inline int bits(const BitStreamReader &gb) {
        return static_cast<int>(gb.get_position_bytes() * 8 + static_cast<size_t>(gb.get_bit_idx()));
    }

    // thread_local: decoding several streams concurrently must not make these
    // counters race (the traces of one Decoder would also mix otherwise).
    struct TraceCounters {
        int frame = -1;
        int chan = 0;
        int sub = 0;
        int kind = 0; // 0 = residual block, 1 = filter warmup block
    };

    inline TraceCounters &state() {
        static thread_local TraceCounters counters;
        return counters;
    }
} // namespace takdecomp::trace
#endif // TAK_DECODER_TRACE_HPP
