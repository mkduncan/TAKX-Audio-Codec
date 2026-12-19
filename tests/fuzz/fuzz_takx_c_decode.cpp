// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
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

    struct MemWriter {
        std::vector<uint8_t> buf;
        size_t pos = 0u;
        size_t fail_after = std::numeric_limits<size_t>::max();
    };

    int64_t mem_write(void *ud, const void *src, size_t bytes) {
        auto *mw = static_cast<MemWriter *>(ud);
        if (mw->pos >= mw->fail_after || bytes > mw->fail_after - mw->pos) return -1;
        if (bytes > std::numeric_limits<size_t>::max() - mw->pos) return -1;
        size_t const end = mw->pos + bytes;
        if (end > mw->buf.size()) mw->buf.resize(end);
        if (bytes > 0u) {
            std::memcpy(mw->buf.data() + mw->pos, src, bytes);
            mw->pos = end;
        }
        return static_cast<int64_t>(bytes);
    }

    int64_t mem_write_seek(void *ud, int64_t offset, takx_seek_whence whence) {
        auto *mw = static_cast<MemWriter *>(ud);
        int64_t base = 0;
        if (whence == TAKX_SEEK_CUR)
            base = static_cast<int64_t>(mw->pos);
        else if (whence == TAKX_SEEK_END)
            base = static_cast<int64_t>(mw->buf.size());
        else if (whence != TAKX_SEEK_SET)
            return -1;
        if ((offset > 0 && base > INT64_MAX - offset) || (offset < 0 && base < -offset)) return -1;
        int64_t const next = base + offset;
        if (next < 0 || static_cast<uint64_t>(next) > static_cast<uint64_t>(mw->buf.size())) return -1;
        mw->pos = static_cast<size_t>(next);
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

    // Exercises the C11 encoder across all sample formats (Int8..32, Float32/64), presets (-p0..-p4m),
    // optional tags, wave_head/wave_tail, seekable/unseekable write callbacks, and write-error fault
    // injection; on valid non-fault-injected runs, asserts bit-exact roundtrip through takx_decoder.
    void exercise_encoder(const uint8_t *data, size_t size) {
        if (size < 6u) return;

        static constexpr std::array<uint32_t, 8> kRates = {
            8000u, 11025u, 16000u, 22050u, 44100u, 48000u, 96000u, 192000u,
        };
        uint8_t const b0 = data[0];
        uint8_t const b1 = data[1];
        uint8_t const b2 = data[2];
        uint8_t const b3 = data[3];
        uint8_t const b4 = data[4];
        uint8_t const b5 = data[5];

        // Occasionally pass an out-of-range sample format (6) to exercise validation.
        int const fmt_raw = static_cast<int>(b0 % 7u);
        uint16_t const channels = static_cast<uint16_t>(1u + ((b0 >> 3) % 6u));
        uint32_t const sr = kRates[b1 & 0x07u];
        int const p_sel = static_cast<int>((b1 >> 3) % 6u);
        int const preset = (p_sel <= 4) ? p_sel : 4;
        int const max_comp = (p_sel == 5) ? 1 : 0;
        int const extra_search = ((b1 & 0x80u) != 0u) ? 1 : 0;
        bool const allow_seek = (b2 & 0x01u) != 0u;
        bool const unknown_len = allow_seek && ((b2 & 0x02u) != 0u);
        bool const inject_fail = (b2 & 0x04u) != 0u;
        bool const add_tags = (b2 & 0x08u) != 0u;
        bool const add_wmeta = (b2 & 0x10u) != 0u;
        int const threads = ((b2 & 0x20u) != 0u) ? 2 : 1;

        takx_encoder_config cfg;
        takx_encoder_config_init(&cfg);
        cfg.sample_format = static_cast<takx_sample_format>(fmt_raw);
        cfg.channels = channels;
        cfg.sample_rate = sr;
        cfg.channel_mask = (channels == 6u) ? 0x3Fu : 0u;
        cfg.preset = preset;
        cfg.extra_search = extra_search;
        cfg.max_compression = max_comp;
        cfg.threads = threads;
        cfg.write_seek_table = (b2 & 0x40u) ? 0 : 1;
        cfg.write_md5 = (b2 & 0x80u) ? 0 : 1;
        cfg.enable_adaptive_frames = (b3 & 0x01u) ? 0 : 1;

        uint32_t const bps = takx_sample_format_bits(cfg.sample_format);
        size_t const bpf = (bps > 0u) ? (static_cast<size_t>(channels) * (bps / 8u)) : 0u;

        const uint8_t *payload = data + 6u;
        size_t payload_len = size - 6u;

        // Bound frame count so high presets stay well below libFuzzer's 10 s timeout under ASan+UBSan.
        static constexpr std::array<size_t, 6> kMaxSamples = {1024u, 512u, 256u, 128u, 64u, 64u};
        size_t n_frames = 0u;
        if (bpf > 0u) {
            size_t const cap = std::max<size_t>(1u, kMaxSamples[static_cast<size_t>(p_sel)] / channels);
            n_frames = std::min(cap, payload_len / bpf);
        }
        size_t const pcm_bytes = n_frames * bpf;

        std::array<uint8_t, 44> fake_head{};
        std::array<uint8_t, 8> fake_tail{};
        if (add_wmeta) {
            std::memcpy(fake_head.data(), "RIFF", 4u);
            std::memcpy(fake_head.data() + 8u, "WAVE", 4u);
            std::memcpy(fake_tail.data(), "JUNK", 4u);
            cfg.wave_head = fake_head.data();
            cfg.wave_head_size = fake_head.size();
            if ((b3 & 0x02u) != 0u) {
                cfg.wave_tail = fake_tail.data();
                cfg.wave_tail_size = fake_tail.size();
            }
        }
        cfg.total_samples = unknown_len ? 0u : static_cast<uint64_t>(n_frames);

        MemWriter mw{};
        if (inject_fail) {
            mw.fail_after = static_cast<size_t>(b4) * 4u;
        }
        takx_encoder_callbacks ecb{mem_write, allow_seek ? mem_write_seek : nullptr, &mw};
        takx_encoder *enc = nullptr;
        takx_status st = takx_encoder_create(&ecb, &cfg, &enc);
        if (bps == 0u) {
            if (st == TAKX_OK || enc != nullptr) std::abort();
            return;
        }
        if (st != TAKX_OK || enc == nullptr) {
            takx_encoder_destroy(enc);
            if (!inject_fail) std::abort();
            return;
        }

        std::string tag_val;
        if (add_tags) {
            size_t const tlen = static_cast<size_t>(b5 & 0x1Fu);
            tag_val.reserve(tlen);
            for (size_t i = 0; i < tlen; ++i) {
                uint8_t const c = (i < payload_len) ? payload[i] : b5;
                tag_val.push_back(static_cast<char>(32u + (c % 95u)));
            }
            if (takx_encoder_add_tag(enc, "TITLE", tag_val.c_str()) != TAKX_OK) std::abort();
            if ((b5 & 0x20u) != 0u && takx_encoder_add_tag(enc, "ARTIST", "fuzz") != TAKX_OK) std::abort();
        }

        // Feed PCM in irregular chunks (including a 0-frame call when requested).
        size_t sent = 0u;
        size_t const step = 1u + static_cast<size_t>(b4 & 0x3Fu);
        if ((b3 & 0x04u) != 0u) {
            st = takx_encoder_write_frames(enc, nullptr, 0u);
        }
        while (st == TAKX_OK && sent < n_frames) {
            size_t const take = std::min(step, n_frames - sent);
            st = takx_encoder_write_frames(enc, payload + sent * bpf, take);
            sent += take;
        }
        if (st == TAKX_OK) {
            st = takx_encoder_finish(enc);
        }
        takx_encoder_destroy(enc);

        if (st != TAKX_OK) {
            if (!inject_fail) std::abort();
            return;
        }

        // Bit-exact roundtrip verification through takx_decoder.
        MemReader mr{mw.buf.data(), mw.buf.size(), 0u};
        takx_decoder_callbacks dcb{mem_read, mem_seek, &mr};
        takx_decoder_options dopts;
        takx_decoder_options_init(&dopts);
        dopts.verify_md5 = 1;
        takx_decoder *dec = nullptr;
        if (takx_decoder_open(&dcb, &dopts, &dec) != TAKX_OK || dec == nullptr) std::abort();

        takx_stream_info info{};
        if (takx_decoder_get_info(dec, &info) != TAKX_OK) std::abort();
        if (info.channels != channels || info.sample_rate != sr ||
            info.sample_format != static_cast<uint8_t>(fmt_raw) ||
            info.total_samples != static_cast<uint64_t>(n_frames)) {
            std::abort();
        }
        if (add_tags) {
            const char *v = nullptr;
            size_t vl = 0u;
            if (takx_decoder_find_tag(dec, "TITLE", &v, &vl) != TAKX_OK || v == nullptr || vl != tag_val.size() ||
                std::memcmp(v, tag_val.data(), vl) != 0) {
                std::abort();
            }
        }

        std::vector<uint8_t> decoded(std::max<size_t>(pcm_bytes, bpf));
        size_t got_total = 0u;
        size_t const rstep = 1u + static_cast<size_t>(b5 & 0x3Fu);
        while (got_total < n_frames) {
            size_t got = 0u;
            if (takx_decoder_read_frames(dec, decoded.data() + got_total * bpf, std::min(rstep, n_frames - got_total),
                                         &got) != TAKX_OK) {
                std::abort();
            }
            if (got == 0u) std::abort();
            got_total += got;
        }
        size_t eof_got = 1u;
        if (takx_decoder_read_frames(dec, decoded.data(), 1u, &eof_got) != TAKX_OK || eof_got != 0u) std::abort();
        if (pcm_bytes > 0u && std::memcmp(decoded.data(), payload, pcm_bytes) != 0) std::abort();

        if (n_frames > 0u) {
            uint64_t const mid = static_cast<uint64_t>(b3) % static_cast<uint64_t>(n_frames);
            if (takx_decoder_seek(dec, mid) != TAKX_OK) std::abort();
            std::vector<uint8_t> tail_buf((n_frames - static_cast<size_t>(mid)) * bpf);
            size_t tail_got = 0u;
            if (takx_decoder_read_frames(dec, tail_buf.data(), n_frames - static_cast<size_t>(mid), &tail_got) !=
                    TAKX_OK ||
                tail_got != n_frames - static_cast<size_t>(mid) ||
                std::memcmp(tail_buf.data(), payload + static_cast<size_t>(mid) * bpf, tail_buf.size()) != 0) {
                std::abort();
            }
        }
        takx_decoder_close(dec);
    }

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1u || size > (1u << 20)) return 0;
    uint8_t const mode = static_cast<uint8_t>(data[size - 1u] ^ static_cast<uint8_t>(size & 0xFFu));
    exercise_decoder(data, size, true, mode);
    if ((mode & 0x02u) != 0u) {
        exercise_decoder(data, size, false, mode);
    }
    if ((mode & 0x04u) != 0u && size >= 7u) {
        exercise_encoder(data, size - 1u);
    }
    return 0;
}
