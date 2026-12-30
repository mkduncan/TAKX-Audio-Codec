// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
// The decoder makes its tables when a stream first needs them. When there is no memory for one, the caller gets that
// error, and the same stream decodes once there is. compare_writable_data.py compares this program with one that is
// built without the library (TAKX_MEMORY_TEST_BASELINE).
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

namespace {

    size_t g_refuse_from = SIZE_MAX;

} // namespace

// GCC takes a free() that it has inlined for one that does not belong to the new.
#ifdef _MSC_VER
    #define NOT_INLINED __declspec(noinline)
#else
    #define NOT_INLINED __attribute__((noinline))
#endif

NOT_INLINED void *operator new(size_t size) {
    void *const p = size < g_refuse_from ? std::malloc(size > 0 ? size : 1) : nullptr;
    if (p == nullptr) throw std::bad_alloc();
    return p;
}

NOT_INLINED void operator delete(void *p) noexcept {
    std::free(p);
}

NOT_INLINED void operator delete(void *p, size_t /*size*/) noexcept {
    std::free(p);
}

#ifdef TAKX_MEMORY_TEST_BASELINE

int main() {
    std::vector<uint8_t> const bytes(16);
    return bytes.data() == nullptr ? 1 : 0;
}

#else

#include "takx/takx.h"

namespace {

    constexpr size_t kSmallestTable = size_t{192} << 10;
    constexpr size_t kSamples = 11025; // so few that no buffer of the decoder is as large as a table

    struct Stream {
        std::vector<uint8_t> bytes;
        size_t pos = 0;
    };

    int64_t write_bytes(void *user, const void *src, size_t n) {
        auto *s = static_cast<Stream *>(user);
        const auto *p = static_cast<const uint8_t *>(src);
        s->bytes.insert(s->bytes.end(), p, p + n);
        return static_cast<int64_t>(n);
    }

    int64_t read_bytes(void *user, void *dst, size_t n) {
        auto *s = static_cast<Stream *>(user);
        size_t const got = n < s->bytes.size() - s->pos ? n : s->bytes.size() - s->pos;
        if (got > 0) std::memcpy(dst, s->bytes.data() + s->pos, got);
        s->pos += got;
        return static_cast<int64_t>(got);
    }

    takx_status encode(const std::vector<int16_t> &pcm, int preset, Stream &out) {
        takx_encoder_config cfg{};
        takx_encoder_config_init(&cfg);
        cfg.sample_format = TAKX_SAMPLE_INT16;
        cfg.channels = 1;
        cfg.sample_rate = 44100;
        cfg.total_samples = pcm.size();
        cfg.threads = 1;
        cfg.preset = preset;
        takx_encoder_callbacks const cb{write_bytes, nullptr, &out};
        takx_encoder *enc = nullptr;
        takx_status st = takx_encoder_create(&cb, &cfg, &enc);
        if (st == TAKX_OK) st = takx_encoder_write_frames(enc, pcm.data(), pcm.size());
        if (st == TAKX_OK) st = takx_encoder_finish(enc);
        takx_encoder_destroy(enc);
        return st;
    }

    // With `refuse`, there is no memory for blocks of the size of a table.
    takx_status decode(Stream &in, bool refuse, std::vector<int16_t> &pcm) {
        in.pos = 0;
        pcm.assign(kSamples, 0);
        takx_decoder_options opts{};
        takx_decoder_options_init(&opts);
        takx_decoder_callbacks const cb{read_bytes, nullptr, &in};
        takx_decoder *dec = nullptr;
        takx_status st = takx_decoder_open(&cb, &opts, &dec);
        g_refuse_from = refuse ? kSmallestTable : SIZE_MAX;
        size_t done = 0;
        while (st == TAKX_OK && done < pcm.size()) {
            size_t got = 0;
            st = takx_decoder_read_frames(dec, pcm.data() + done, pcm.size() - done, &got);
            if (got == 0) break;
            done += got;
        }
        g_refuse_from = SIZE_MAX;
        takx_decoder_close(dec);
        return st;
    }

} // namespace

int main() {
    std::vector<int16_t> pcm(kSamples);
    uint32_t noise = 1;
    int32_t level = 0;
    for (auto &s : pcm) {
        noise = noise * 1664525u + 1013904223u;
        level = level * 7 / 8 + static_cast<int32_t>(noise >> 20) - 2048;
        s = static_cast<int16_t>(level);
    }
    int refused = 0;
    for (int preset = 0; preset <= 4; ++preset) {
        Stream stream;
        if (encode(pcm, preset, stream) != TAKX_OK) {
            std::printf("FAIL: preset %d did not encode\n", preset);
            return 1;
        }
        std::vector<int16_t> got;
        // Streams that need the same table share it, and some need none.
        takx_status const without_memory = decode(stream, true, got);
        if (without_memory == TAKX_ERR_NO_MEMORY) {
            ++refused;
        } else if (without_memory != TAKX_OK || got != pcm) {
            std::printf("FAIL: preset %d without memory: %s\n", preset, takx_status_string(without_memory));
            return 1;
        }
        if (decode(stream, false, got) != TAKX_OK || got != pcm) {
            std::printf("FAIL: preset %d was not decoded after the error\n", preset);
            return 1;
        }
        // The table is there now, and nothing else is that large.
        if (decode(stream, true, got) != TAKX_OK || got != pcm) {
            std::printf("FAIL: preset %d makes its tables again, or another block is as large\n", preset);
            return 1;
        }
    }
    if (refused == 0) {
        std::puts("FAIL: no preset reported the missing memory");
        return 1;
    }
    std::printf("PASS: %d of 5 presets had no memory for a table, said so, and worked later\n", refused);
    return 0;
}

#endif
