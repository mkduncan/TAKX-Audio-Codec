// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

    struct MemReader {
        const uint8_t *data;
        size_t size;
        size_t pos;
    };

    int64_t mem_read(void *ud, void *dst, size_t bytes) {
        auto *mr = static_cast<MemReader *>(ud);
        size_t const rem = mr->size - mr->pos;
        size_t const take = (bytes < rem) ? bytes : rem;
        if (take > 0u) {
            std::memcpy(dst, mr->data + mr->pos, take);
            mr->pos += take;
        }
        return static_cast<int64_t>(take);
    }

    int64_t mem_seek(void *ud, int64_t offset, takx_seek_whence whence) {
        auto *mr = static_cast<MemReader *>(ud);
        int64_t base = 0;
        if (whence == TAKX_SEEK_CUR)
            base = static_cast<int64_t>(mr->pos);
        else if (whence == TAKX_SEEK_END)
            base = static_cast<int64_t>(mr->size);
        else if (whence != TAKX_SEEK_SET)
            return -1;
        if ((offset > 0 && base > INT64_MAX - offset) || (offset < 0 && base < -offset)) return -1;
        int64_t const next = base + offset;
        if (next < 0 || static_cast<uint64_t>(next) > static_cast<uint64_t>(mr->size)) return -1;
        mr->pos = static_cast<size_t>(next);
        return next;
    }

    void exercise_decoder(const uint8_t *data, size_t size, bool allow_seek, uint8_t mode_byte) {
        MemReader mr{data, size, 0u};
        takx_decoder_callbacks cb{mem_read, allow_seek ? mem_seek : nullptr, &mr};
        takx_decoder_options opts;
        takx_decoder_options_init(&opts);
        opts.verify_md5 = (mode_byte & 1u) ? 1 : 0;

        takx_decoder *dec = nullptr;
        if (takx_decoder_open(&cb, &opts, &dec) != TAKX_OK || dec == nullptr) return;

        takx_stream_info info{};
        if (takx_decoder_get_info(dec, &info) == TAKX_OK && info.bytes_per_frame > 0u) {
            size_t const ntags = takx_decoder_get_tag_count(dec);
            for (size_t i = 0; i < ntags && i < 64u; ++i) {
                const char *k = nullptr;
                const char *v = nullptr;
                size_t kl = 0u;
                size_t vl = 0u;
                if (takx_decoder_get_tag(dec, i, &k, &kl, &v, &vl) == TAKX_OK && k != nullptr) {
                    (void)takx_decoder_find_tag(dec, k, &v, &vl);
                }
            }

            size_t const chunk_frames = 1u + static_cast<size_t>(mode_byte % 127u) * 3u;
            std::vector<uint8_t> pcm(chunk_frames * info.bytes_per_frame);
            uint64_t total_read = 0u;
            constexpr uint64_t kMaxFuzzFrames = 262144u;
            while (total_read < kMaxFuzzFrames) {
                size_t got = 0u;
                takx_status const st = takx_decoder_read_frames(dec, pcm.data(), chunk_frames, &got);
                if (st != TAKX_OK || got == 0u) break;
                total_read += got;
            }

            if (allow_seek && info.total_samples > 0u && info.total_samples <= kMaxFuzzFrames) {
                uint64_t const target = (static_cast<uint64_t>(mode_byte) * info.total_samples) / 256u;
                if (takx_decoder_seek(dec, target) == TAKX_OK) {
                    size_t got = 0u;
                    (void)takx_decoder_read_frames(dec, pcm.data(), chunk_frames, &got);
                }
                if (takx_decoder_seek(dec, 0u) == TAKX_OK) {
                    size_t got = 0u;
                    (void)takx_decoder_read_frames(dec, pcm.data(), 1u, &got);
                }
            }
        }
        takx_decoder_close(dec);
    }

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1u || size > (1u << 20)) return 0;
    uint8_t const mode = static_cast<uint8_t>(data[size - 1u] ^ static_cast<uint8_t>(size & 0xFFu));
    exercise_decoder(data, size, true, mode);
    if ((mode & 2u) != 0u) {
        exercise_decoder(data, size, false, mode);
    }
    return 0;
}
