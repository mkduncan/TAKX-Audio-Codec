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
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {

    struct MemReader {
        const uint8_t *data;
        size_t size;
        size_t pos;
        size_t fail_after = std::numeric_limits<size_t>::max();
    };

    int64_t mem_read(void *ud, void *dst, size_t bytes) {
        auto *mr = static_cast<MemReader *>(ud);
        if (mr->pos >= mr->fail_after) return -1;
        size_t const cap = mr->fail_after - mr->pos;
        size_t const rem = mr->size - mr->pos;
        size_t const take = std::min({bytes, rem, cap});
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

    bool decode_to_pcm_bounded(const uint8_t *data, size_t size, std::vector<uint8_t> &pcm_out,
                               takx_stream_info &info_out, bool verify_md5) {
        MemReader mr{data, size, 0u};
        takx_decoder_callbacks cb{mem_read, mem_seek, &mr};
        takx_decoder_options opts;
        takx_decoder_options_init(&opts);
        opts.verify_md5 = verify_md5 ? 1 : 0;

        takx_decoder *dec = nullptr;
        if (takx_decoder_open(&cb, &opts, &dec) != TAKX_OK || dec == nullptr) return false;

        bool ok = false;
        info_out = takx_stream_info{};
        if (takx_decoder_get_info(dec, &info_out) == TAKX_OK && info_out.bytes_per_frame > 0u) {
            constexpr uint64_t kMaxFuzzFrames = 262144u;
            if (info_out.total_samples <= kMaxFuzzFrames) {
                pcm_out.clear();
                size_t const chunk_frames = 256u;
                std::vector<uint8_t> tmp(chunk_frames * info_out.bytes_per_frame);
                uint64_t total_read = 0u;
                ok = true;
                while (total_read <= kMaxFuzzFrames) {
                    size_t got = 0u;
                    takx_status const st = takx_decoder_read_frames(dec, tmp.data(), chunk_frames, &got);
                    if (st != TAKX_OK) {
                        ok = false;
                        break;
                    }
                    if (got == 0u) break;
                    total_read += got;
                    if (total_read > kMaxFuzzFrames) {
                        ok = false;
                        break;
                    }
                    pcm_out.insert(pcm_out.end(), tmp.data(), tmp.data() + got * info_out.bytes_per_frame);
                }
                if (ok && total_read != info_out.total_samples) std::abort(); // the length reported on opening
            }
        }
        takx_decoder_close(dec);
        return ok;
    }

    void decode_all_and_verify_tags(const std::vector<uint8_t> &takx_buf, uint16_t exp_ch, uint32_t exp_sr,
                                    uint8_t exp_fmt, size_t exp_frames, size_t bpf, const uint8_t *exp_pcm,
                                    size_t pcm_bytes, uint8_t seek_seed,
                                    const std::vector<std::pair<std::string, std::string>> &exp_tags) {
        MemReader mr{takx_buf.data(), takx_buf.size(), 0u};
        takx_decoder_callbacks dcb{mem_read, mem_seek, &mr};
        takx_decoder_options dopts;
        takx_decoder_options_init(&dopts);
        dopts.verify_md5 = 1;
        takx_decoder *dec = nullptr;
        if (takx_decoder_open(&dcb, &dopts, &dec) != TAKX_OK || dec == nullptr) std::abort();

        takx_stream_info info{};
        if (takx_decoder_get_info(dec, &info) != TAKX_OK) std::abort();
        if (info.channels != exp_ch || info.sample_rate != exp_sr || info.sample_format != exp_fmt ||
            info.total_samples != static_cast<uint64_t>(exp_frames)) {
            std::abort();
        }
        if (takx_decoder_get_tag_count(dec) != exp_tags.size()) std::abort();
        for (const auto &kv : exp_tags) {
            const char *v = nullptr;
            size_t vl = 0u;
            if (takx_decoder_find_tag(dec, kv.first.c_str(), &v, &vl) != TAKX_OK || v == nullptr ||
                vl != kv.second.size() || (vl > 0u && std::memcmp(v, kv.second.data(), vl) != 0)) {
                std::abort();
            }
        }

        std::vector<uint8_t> decoded(std::max<size_t>(pcm_bytes, bpf));
        size_t got_total = 0u;
        size_t const rstep = 1u + static_cast<size_t>(seek_seed & 0x3Fu);
        while (got_total < exp_frames) {
            size_t got = 0u;
            if (takx_decoder_read_frames(dec, decoded.data() + got_total * bpf, std::min(rstep, exp_frames - got_total),
                                         &got) != TAKX_OK) {
                std::abort();
            }
            if (got == 0u) std::abort();
            got_total += got;
        }
        size_t eof_got = 1u;
        if (takx_decoder_read_frames(dec, decoded.data(), 1u, &eof_got) != TAKX_OK || eof_got != 0u) std::abort();
        if (pcm_bytes > 0u && std::memcmp(decoded.data(), exp_pcm, pcm_bytes) != 0) std::abort();

        if (exp_frames > 0u) {
            uint64_t const mid = static_cast<uint64_t>(seek_seed) % static_cast<uint64_t>(exp_frames);
            if (takx_decoder_seek(dec, mid) != TAKX_OK) std::abort();
            std::vector<uint8_t> tail_buf((exp_frames - static_cast<size_t>(mid)) * bpf);
            size_t tail_got = 0u;
            if (takx_decoder_read_frames(dec, tail_buf.data(), exp_frames - static_cast<size_t>(mid), &tail_got) !=
                    TAKX_OK ||
                tail_got != exp_frames - static_cast<size_t>(mid) ||
                std::memcmp(tail_buf.data(), exp_pcm + static_cast<size_t>(mid) * bpf, tail_buf.size()) != 0) {
                std::abort();
            }
        }
        takx_decoder_close(dec);
    }

    // Exercises takx_rewrite_tags on arbitrary/damaged fuzz inputs (including invalid args,
    // seekable/unseekable reads, fault-injected writes, and 0/1/multi-tag rewrites with duplicate
    // keys). When a non-fault-injected rewrite succeeds and the input decodes cleanly, asserts
    // rewritten tags and decoded PCM match exactly.
    void exercise_rewrite_tags_raw(const uint8_t *data, size_t size, uint8_t mode) {
        if (size < 2u) return;
        bool const is_tkx2 = (size >= 6u && std::memcmp(data, "TKX2", 4u) == 0);
        uint8_t const sel = is_tkx2 ? data[size - 1u] : data[0];
        size_t const stream_len = is_tkx2 ? (size - 1u) : size;
        bool const allow_seek = (sel & 0x01u) != 0u;
        bool const inject_fail = (sel & 0x02u) != 0u;
        bool const test_invalid = (sel & 0x04u) != 0u;
        bool const sweep_faults = (sel & 0x80u) != 0u;
        size_t const n_req_base = static_cast<size_t>((sel >> 3) & 0x0Fu);
        size_t const n_req =
            (n_req_base == 0u) ? 0u : ((n_req_base <= 4u) ? n_req_base : (n_req_base + ((mode ^ sel) % 10u)));

        if (test_invalid) {
            MemReader mr{data, stream_len, 0u};
            MemWriter mw{};
            takx_decoder_callbacks rcb{mem_read, nullptr, &mr};
            takx_encoder_callbacks wcb{mem_write, nullptr, &mw};
            takx_decoder_callbacks bad_rcb{nullptr, nullptr, &mr};
            takx_encoder_callbacks bad_wcb{nullptr, nullptr, &mw};
            takx_tag_entry bad_empty{"", "v"};
            takx_tag_entry bad_null{"TITLE", nullptr};
            takx_tag_entry bad_null_key{nullptr, "v"};
            if (takx_rewrite_tags(nullptr, &wcb, nullptr, 0u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags(&bad_rcb, &wcb, nullptr, 0u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags(&rcb, nullptr, nullptr, 0u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags(&rcb, &bad_wcb, nullptr, 0u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags(&rcb, &wcb, &bad_empty, 1u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags(&rcb, &wcb, &bad_null, 1u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags(&rcb, &wcb, &bad_null_key, 1u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags(&rcb, &wcb, nullptr, 1u) != TAKX_ERR_INVALID_ARG) std::abort();

            takx_tag_sized const no_key{nullptr, 1u, "v", 1u};
            takx_tag_sized const empty_key{"TITLE", 0u, "v", 1u};
            takx_tag_sized const no_value{"TITLE", 5u, nullptr, 1u};
            std::array<takx_tag_sized, 2> const twice{{{"TITLE", 5u, "a", 1u}, {"TITLE", 5u, "b", 1u}}};
            if (takx_rewrite_tags_sized(nullptr, &wcb, nullptr, 0u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags_sized(&bad_rcb, &wcb, nullptr, 0u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags_sized(&rcb, nullptr, nullptr, 0u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags_sized(&rcb, &bad_wcb, nullptr, 0u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags_sized(&rcb, &wcb, nullptr, 1u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags_sized(&rcb, &wcb, &no_key, 1u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags_sized(&rcb, &wcb, &empty_key, 1u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags_sized(&rcb, &wcb, &no_value, 1u) != TAKX_ERR_INVALID_ARG) std::abort();
            if (takx_rewrite_tags_sized(&rcb, &wcb, twice.data(), twice.size()) != TAKX_ERR_INVALID_ARG) std::abort();
        }

        static const char *const kKeys[8] = {
            "TITLE",
            "ARTIST",
            "ALBUM",
            "TITLE",
            "MUSICBRAINZ_ALBUMARTISTID",
            "REPLAYGAIN_TRACK_PEAK_VALUE",
            "ENCODER_SETTINGS_LONG_KEY",
            "COMMENT_EXTENDED_METADATA_KEY",
        };
        std::vector<std::string> dyn_keys;
        std::vector<std::string> vals;
        std::vector<takx_tag_entry> entries;
        std::map<std::string, std::string> expected_map;
        dyn_keys.reserve(n_req);
        vals.reserve(n_req);
        entries.reserve(n_req);
        for (size_t i = 0u; i < n_req; ++i) {
            std::string key_str;
            if (i < 8u) {
                key_str = kKeys[(i + (mode & 0x07u)) % 8u];
            } else if (i % 3u == 0u) {
                key_str = kKeys[(i + (mode & 0x07u)) % 8u];
            } else {
                key_str = "LONG_FUZZ_TAG_KEY_INDEX_" + std::to_string(i / 10u) + std::to_string(i % 10u);
            }
            uint8_t const len_seed = data[(1u + i) % size];
            size_t const vlen = (i == 0u && (len_seed & 0x0Fu) == 0u) ? 0u : static_cast<size_t>(len_seed % 128u);
            std::string val;
            val.reserve(vlen);
            for (size_t j = 0u; j < vlen; ++j) {
                uint8_t const c = data[(1u + i + j) % size];
                val.push_back(static_cast<char>(32u + (c % 95u)));
            }
            dyn_keys.push_back(std::move(key_str));
            vals.push_back(std::move(val));
            expected_map[dyn_keys.back()] = vals.back();
        }
        for (size_t i = 0u; i < n_req; ++i) {
            entries.push_back(takx_tag_entry{dyn_keys[i].c_str(), vals[i].c_str()});
        }

        if (inject_fail) {
            const takx_tag_entry *ent_ptr = entries.empty() ? nullptr : entries.data();
            if (sweep_faults) {
                // Dynamically derive exact TKX2 header/chunk/footer read-failure boundaries.
                std::vector<size_t> read_offsets;
                read_offsets.reserve(24u);
                auto add_read_off = [&](size_t off) {
                    if (read_offsets.size() >= 24u || off > stream_len) return;
                    if (std::find(read_offsets.begin(), read_offsets.end(), off) == read_offsets.end()) {
                        read_offsets.push_back(off);
                    }
                };
                add_read_off(0u);
                add_read_off(16u);
                if (stream_len >= 34u && std::memcmp(data, "TKX2", 4u) == 0) {
                    add_read_off(34u);
                    bool saw_r_wm = false;
                    bool saw_r_st = false;
                    bool saw_r_tags = false;
                    bool saw_r_af = false;
                    size_t pos = 34u;
                    while (pos < stream_len) {
                        uint8_t const ctype = data[pos];
                        if (ctype == 0xFFu) {
                            add_read_off(pos + 1u);
                            add_read_off(pos + 49u); // while looking for data after the footer
                            break;
                        }
                        if (stream_len - pos < 9u) break;
                        uint64_t plen = 0u;
                        for (size_t k = 0u; k < 8u; ++k) {
                            plen |= static_cast<uint64_t>(data[pos + 1u + k]) << (8u * k);
                        }
                        if (stream_len - pos < 13u || plen > static_cast<uint64_t>(stream_len - pos - 13u)) break;
                        auto add_r_chunk = [&]() {
                            add_read_off(pos + 1u);
                            if (plen > 0u) add_read_off(pos + 9u);
                            add_read_off(pos + 9u + static_cast<size_t>(plen));
                        };
                        if (ctype == 0x01u && !saw_r_wm) {
                            saw_r_wm = true;
                            add_r_chunk();
                        } else if (ctype == 0x02u && !saw_r_st) {
                            saw_r_st = true;
                            add_r_chunk();
                        } else if (ctype == 0x03u && !saw_r_tags) {
                            saw_r_tags = true;
                            add_r_chunk();
                        } else if (ctype == 0x10u && !saw_r_af) {
                            saw_r_af = true;
                            add_r_chunk();
                        }
                        pos += 13u + static_cast<size_t>(plen);
                    }
                } else {
                    add_read_off(stream_len / 4u);
                    add_read_off(stream_len / 2u);
                    if (stream_len > 16u) add_read_off(stream_len - 16u);
                }
                for (size_t off : read_offsets) {
                    MemReader rmr{data, stream_len, 0u, off};
                    MemWriter rmw{};
                    takx_decoder_callbacks rcb{mem_read, allow_seek ? mem_seek : nullptr, &rmr};
                    takx_encoder_callbacks wcb{mem_write, nullptr, &rmw};
                    (void)takx_rewrite_tags(&rcb, &wcb, ent_ptr, entries.size());
                }

                // Derive exact chunk header/payload/CRC write-failure offsets from a clean rewrite pass.
                std::vector<size_t> write_offsets;
                write_offsets.reserve(24u);
                auto add_write_off = [&](size_t off) {
                    if (write_offsets.size() >= 24u) return;
                    if (std::find(write_offsets.begin(), write_offsets.end(), off) == write_offsets.end()) {
                        write_offsets.push_back(off);
                    }
                };
                add_write_off(0u);
                add_write_off(34u);

                MemReader bmr{data, stream_len, 0u};
                MemWriter bmw{};
                takx_decoder_callbacks brcb{mem_read, allow_seek ? mem_seek : nullptr, &bmr};
                takx_encoder_callbacks bwcb{mem_write, nullptr, &bmw};
                takx_status const base_st = takx_rewrite_tags(&brcb, &bwcb, ent_ptr, entries.size());
                if (base_st == TAKX_OK && bmw.buf.size() >= 83u) {
                    const uint8_t *out = bmw.buf.data();
                    size_t const out_sz = bmw.buf.size();
                    bool saw_wm = false;
                    bool saw_tags = false;
                    bool saw_af = false;
                    bool saw_st = false;
                    size_t pos = 34u;
                    while (pos < out_sz) {
                        uint8_t const ctype = out[pos];
                        if (ctype == 0xFFu) {
                            add_write_off(pos);
                            if (pos + 16u < out_sz) add_write_off(pos + 16u);
                            break;
                        }
                        if (pos + 9u > out_sz) break;
                        uint64_t plen = 0u;
                        for (size_t k = 0u; k < 8u; ++k) {
                            plen |= static_cast<uint64_t>(out[pos + 1u + k]) << (8u * k);
                        }
                        if (out_sz - pos < 13u || plen > static_cast<uint64_t>(out_sz - pos - 13u)) break;
                        auto add_chunk_offs = [&]() {
                            add_write_off(pos);
                            if (plen > 0u) add_write_off(pos + 9u);
                            add_write_off(pos + 9u + static_cast<size_t>(plen));
                        };
                        if (ctype == 0x01u && !saw_wm) {
                            saw_wm = true;
                            add_chunk_offs();
                        } else if (ctype == 0x03u && !saw_tags) {
                            saw_tags = true;
                            add_chunk_offs();
                        } else if (ctype == 0x10u && !saw_af) {
                            saw_af = true;
                            add_chunk_offs();
                        } else if (ctype == 0x02u && !saw_st) {
                            saw_st = true;
                            add_chunk_offs();
                        }
                        pos += 13u + static_cast<size_t>(plen);
                    }
                }
                for (size_t off : write_offsets) {
                    MemReader wmr{data, stream_len, 0u};
                    MemWriter wmw{};
                    wmw.fail_after = off;
                    takx_decoder_callbacks rcb2{mem_read, allow_seek ? mem_seek : nullptr, &wmr};
                    takx_encoder_callbacks wcb2{mem_write, nullptr, &wmw};
                    (void)takx_rewrite_tags(&rcb2, &wcb2, ent_ptr, entries.size());
                }
            } else {
                size_t const span = std::max<size_t>(stream_len + 64u, 64u);
                size_t const hi = (size > 2u) ? static_cast<size_t>(data[2]) : 0u;
                size_t const fault_off = ((hi << 8) | static_cast<size_t>(data[1])) % span;
                MemReader rmr{data, stream_len, 0u, fault_off};
                MemWriter rmw{};
                takx_decoder_callbacks rcb{mem_read, allow_seek ? mem_seek : nullptr, &rmr};
                takx_encoder_callbacks wcb{mem_write, nullptr, &rmw};
                (void)takx_rewrite_tags(&rcb, &wcb, ent_ptr, entries.size());

                MemReader wmr{data, stream_len, 0u};
                MemWriter wmw{};
                wmw.fail_after = fault_off;
                takx_decoder_callbacks rcb2{mem_read, allow_seek ? mem_seek : nullptr, &wmr};
                takx_encoder_callbacks wcb2{mem_write, nullptr, &wmw};
                (void)takx_rewrite_tags(&rcb2, &wcb2, ent_ptr, entries.size());
            }
            return;
        }

        MemReader mr{data, stream_len, 0u};
        MemWriter mw{};
        takx_decoder_callbacks rcb{mem_read, allow_seek ? mem_seek : nullptr, &mr};
        takx_encoder_callbacks wcb{mem_write, nullptr, &mw};
        takx_status const st =
            takx_rewrite_tags(&rcb, &wcb, entries.empty() ? nullptr : entries.data(), entries.size());
        if (st != TAKX_OK) return;

        // Verify the rewritten stream opens cleanly, carries the exact expected tags, and if the
        // original stream also decoded cleanly within kMaxFuzzFrames, produces identical PCM.
        std::vector<uint8_t> orig_pcm;
        takx_stream_info orig_info{};
        bool const orig_ok = decode_to_pcm_bounded(data, stream_len, orig_pcm, orig_info, false);

        std::vector<uint8_t> rew_pcm;
        takx_stream_info rew_info{};
        if (orig_ok) {
            if (!decode_to_pcm_bounded(mw.buf.data(), mw.buf.size(), rew_pcm, rew_info, false)) std::abort();
            if (rew_info.channels != orig_info.channels || rew_info.sample_rate != orig_info.sample_rate ||
                rew_info.sample_format != orig_info.sample_format ||
                rew_info.total_samples != orig_info.total_samples || rew_pcm != orig_pcm) {
                std::abort();
            }
        }

        MemReader vmr{mw.buf.data(), mw.buf.size(), 0u};
        takx_decoder_callbacks vcb{mem_read, mem_seek, &vmr};
        takx_decoder_options vopts;
        takx_decoder_options_init(&vopts);
        vopts.verify_md5 = 0;
        takx_decoder *vdec = nullptr;
        if (takx_decoder_open(&vcb, &vopts, &vdec) == TAKX_OK && vdec != nullptr) {
            if (takx_decoder_get_tag_count(vdec) != expected_map.size()) std::abort();
            for (const auto &kv : expected_map) {
                const char *v = nullptr;
                size_t vl = 0u;
                if (takx_decoder_find_tag(vdec, kv.first.c_str(), &v, &vl) != TAKX_OK || v == nullptr ||
                    vl != kv.second.size() || (vl > 0u && std::memcmp(v, kv.second.data(), vl) != 0)) {
                    std::abort();
                }
            }
            takx_decoder_close(vdec);
        }

        // The same with lengths: each value gets NULs, as a tag with several values has them, and keeps them.
        std::vector<takx_tag_sized> sized;
        sized.reserve(expected_map.size() + 1u);
        for (auto &kv : expected_map) {
            for (size_t i = 3u; i < kv.second.size(); i += 5u) kv.second[i] = '\0';
            sized.push_back(takx_tag_sized{kv.first.data(), kv.first.size(), kv.second.data(), kv.second.size()});
        }
        MemReader smr{data, stream_len, 0u};
        MemWriter smw{};
        takx_decoder_callbacks srcb{mem_read, allow_seek ? mem_seek : nullptr, &smr};
        takx_encoder_callbacks swcb{mem_write, nullptr, &smw};
        if (takx_rewrite_tags_sized(&srcb, &swcb, sized.empty() ? nullptr : sized.data(), sized.size()) != TAKX_OK) {
            std::abort();
        }
        MemReader svr{smw.buf.data(), smw.buf.size(), 0u};
        takx_decoder_callbacks svcb{mem_read, mem_seek, &svr};
        takx_decoder *sdec = nullptr;
        if (takx_decoder_open(&svcb, &vopts, &sdec) == TAKX_OK && sdec != nullptr) {
            if (takx_decoder_get_tag_count(sdec) != sized.size()) std::abort();
            for (size_t i = 0u; i < sized.size(); ++i) {
                takx_tag_sized got{};
                if (takx_decoder_get_tag_sized(sdec, i, &got) != TAKX_OK || got.key_len != sized[i].key_len ||
                    got.value_len != sized[i].value_len || std::memcmp(got.key, sized[i].key, got.key_len) != 0 ||
                    (got.value_len > 0u && std::memcmp(got.value, sized[i].value, got.value_len) != 0)) {
                    std::abort();
                }
            }
            takx_decoder_close(sdec);
        }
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
        std::vector<std::pair<std::string, std::string>> init_tags;
        if (add_tags) {
            init_tags.emplace_back("TITLE", tag_val);
            if ((b5 & 0x20u) != 0u) init_tags.emplace_back("ARTIST", "fuzz");
        }
        decode_all_and_verify_tags(mw.buf, channels, sr, static_cast<uint8_t>(fmt_raw), n_frames, bpf, payload,
                                   pcm_bytes, b3, init_tags);

        // Lossless tag-rewrite roundtrip: grow -> shrink -> remove, verifying exact PCM & seek tail
        // parity and tag state on every intermediate and final output.
        auto run_rewrite = [&](const std::vector<uint8_t> &src,
                               const std::vector<std::pair<std::string, std::string>> &new_tags) {
            std::vector<takx_tag_entry> ents;
            ents.reserve(new_tags.size());
            for (const auto &kv : new_tags) ents.push_back(takx_tag_entry{kv.first.c_str(), kv.second.c_str()});
            MemReader rmr{src.data(), src.size(), 0u};
            MemWriter rmw{};
            takx_decoder_callbacks rcb{mem_read, mem_seek, &rmr};
            takx_encoder_callbacks wcb{mem_write, nullptr, &rmw};
            if (takx_rewrite_tags(&rcb, &wcb, ents.empty() ? nullptr : ents.data(), ents.size()) != TAKX_OK) {
                std::abort();
            }
            decode_all_and_verify_tags(rmw.buf, channels, sr, static_cast<uint8_t>(fmt_raw), n_frames, bpf, payload,
                                       pcm_bytes, b5, new_tags);
            return rmw.buf;
        };

        std::string grown_title(64u + static_cast<size_t>(b4 & 0x7Fu),
                                static_cast<char>(65u + static_cast<unsigned>(b5 % 26u)));
        std::vector<std::pair<std::string, std::string>> grown_tags = {
            {"ALBUM", "fuzz_album_grown"},
            {"COMMENT", "lossless_rewrite_payload"},
            {"TITLE", grown_title},
        };
        std::vector<uint8_t> const grown_buf = run_rewrite(mw.buf, grown_tags);

        std::vector<std::pair<std::string, std::string>> shrunk_tags = {{"TITLE", "s"}};
        std::vector<uint8_t> const shrunk_buf = run_rewrite(grown_buf, shrunk_tags);

        (void)run_rewrite(shrunk_buf, {});

        // Fault-injected tag rewrite must fail cleanly without crashing.
        {
            MemReader fmr{mw.buf.data(), mw.buf.size(), 0u};
            MemWriter fmw{};
            fmw.fail_after = static_cast<size_t>(b4 & 0x3Fu) * 2u;
            takx_decoder_callbacks rcb{mem_read, nullptr, &fmr};
            takx_encoder_callbacks wcb{mem_write, nullptr, &fmw};
            takx_tag_entry tent{"TITLE", grown_title.c_str()};
            (void)takx_rewrite_tags(&rcb, &wcb, &tent, 1u);
        }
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
    if ((mode & 0x08u) != 0u && size >= 3u) {
        exercise_rewrite_tags_raw(data, size - 1u, mode);
    }
    return 0;
}
