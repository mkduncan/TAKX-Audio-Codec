// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "audio_transcoder_internal.hpp"
#include <string_view>
#include <unordered_map>

namespace takio::detail {

    namespace {
        // =====================================================================
        // Native Pure-C++20 RFC 9639 FLAC (.flac) Lossless Decoder & Encoder
        // =====================================================================
        constexpr size_t kMaxFlacMetaBlockBytes = 0xFFFFFFu;
        constexpr size_t kMaxTagValueBytes = 16u << 20;
        constexpr size_t kMaxFlacPictureRawBytes = 12u << 20; // <= 16 MiB after base64 expansion

        bool ieq_ascii(std::string_view a, std::string_view b) noexcept {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
                    return false;
                }
            }
            return true;
        }

    } // namespace

    // Checks the exact RFC 9639 section 8.8 METADATA_BLOCK_PICTURE binary layout without overflow.
    bool parse_flac_picture_block(std::span<const uint8_t> data, FlacPicture &out) noexcept {
        if (data.size() < 32u || data.size() > kMaxFlacMetaBlockBytes) return false;
        auto const text = [&](size_t at, uint32_t len) {
            return std::string_view(reinterpret_cast<const char *>(data.data()) + at, len);
        };
        out.type = rd_be32(data.data());
        size_t off = 4u; // picture_type (u32 BE)
        if (data.size() - off < 4u) return false;
        uint32_t const mime_len = rd_be32(data.data() + off);
        off += 4u;
        if (static_cast<size_t>(mime_len) > data.size() - off) return false;
        out.mime_type = text(off, mime_len);
        off += static_cast<size_t>(mime_len);
        if (data.size() - off < 4u) return false;
        uint32_t const desc_len = rd_be32(data.data() + off);
        off += 4u;
        if (static_cast<size_t>(desc_len) > data.size() - off) return false;
        out.description = text(off, desc_len);
        off += static_cast<size_t>(desc_len);
        // width (4) + height (4) + depth (4) + colors (4) + data_len (4)
        if (data.size() - off < 20u) return false;
        uint32_t const pic_len = rd_be32(data.data() + off + 16u);
        off += 20u;
        out.data = data.subspan(off);
        return static_cast<size_t>(pic_len) == out.data.size();
    }

    namespace {

        std::string base64_encode(std::span<const uint8_t> raw) {
            static constexpr char kAlpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string out;
            out.reserve(((raw.size() + 2u) / 3u) * 4u);
            size_t i = 0u;
            while (i + 3u <= raw.size()) {
                uint32_t const n = (static_cast<uint32_t>(raw[i]) << 16) | (static_cast<uint32_t>(raw[i + 1u]) << 8) |
                                   static_cast<uint32_t>(raw[i + 2u]);
                out.push_back(kAlpha[(n >> 18) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 12) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 6) & 0x3Fu]);
                out.push_back(kAlpha[n & 0x3Fu]);
                i += 3u;
            }
            size_t const rem = raw.size() - i;
            if (rem == 1u) {
                uint32_t const n = static_cast<uint32_t>(raw[i]) << 16;
                out.push_back(kAlpha[(n >> 18) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 12) & 0x3Fu]);
                out.push_back('=');
                out.push_back('=');
            } else if (rem == 2u) {
                uint32_t const n = (static_cast<uint32_t>(raw[i]) << 16) | (static_cast<uint32_t>(raw[i + 1u]) << 8);
                out.push_back(kAlpha[(n >> 18) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 12) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 6) & 0x3Fu]);
                out.push_back('=');
            }
            return out;
        }

        int base64_val(unsigned char c) noexcept {
            if (c >= 'A' && c <= 'Z') return static_cast<int>(c - 'A');
            if (c >= 'a' && c <= 'z') return static_cast<int>(c - 'a') + 26;
            if (c >= '0' && c <= '9') return static_cast<int>(c - '0') + 52;
            if (c == '+') return 62;
            if (c == '/') return 63;
            return -1;
        }

    } // namespace

    bool base64_decode(std::string_view text, std::vector<uint8_t> &out) {
        out.clear();
        std::string clean;
        clean.reserve(text.size());
        for (char const ch : text) {
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
            clean.push_back(ch);
        }
        if (clean.empty() || (clean.size() % 4u) != 0u) return false;
        size_t const groups = clean.size() / 4u;
        out.reserve(groups * 3u);
        for (size_t g = 0u; g < groups; ++g) {
            size_t const base = g * 4u;
            unsigned char const c0 = static_cast<unsigned char>(clean[base]);
            unsigned char const c1 = static_cast<unsigned char>(clean[base + 1u]);
            unsigned char const c2 = static_cast<unsigned char>(clean[base + 2u]);
            unsigned char const c3 = static_cast<unsigned char>(clean[base + 3u]);
            int const v0 = base64_val(c0);
            int const v1 = base64_val(c1);
            if (v0 < 0 || v1 < 0) return false;
            bool const pad2 = (c2 == '=');
            bool const pad3 = (c3 == '=');
            if (pad2 && !pad3) return false;
            if ((pad2 || pad3) && (g + 1u != groups)) return false;
            int const v2 = pad2 ? 0 : base64_val(c2);
            int const v3 = pad3 ? 0 : base64_val(c3);
            if (v2 < 0 || v3 < 0) return false;
            uint32_t const n = (static_cast<uint32_t>(v0) << 18) | (static_cast<uint32_t>(v1) << 12) |
                               (static_cast<uint32_t>(v2) << 6) | static_cast<uint32_t>(v3);
            out.push_back(static_cast<uint8_t>((n >> 16) & 0xFFu));
            if (!pad2) out.push_back(static_cast<uint8_t>((n >> 8) & 0xFFu));
            if (!pad3) out.push_back(static_cast<uint8_t>(n & 0xFFu));
        }
        return true;
    }

    namespace {
        std::vector<std::string> split_multivalue(const std::string &val) {
            std::vector<std::string> parts;
            size_t start = 0u;
            while (true) {
                size_t const nul = val.find('\0', start);
                if (nul == std::string::npos) {
                    parts.push_back(val.substr(start));
                    break;
                }
                parts.push_back(val.substr(start, nul - start));
                start = nul + 1u;
            }
            return parts;
        }

        using TagMap = std::map<std::string, std::string>;
        using TagLowerIndex = std::unordered_map<std::string, TagMap::iterator>;

        // Returns false when the value does not fit into the limit of one tag.
        bool append_multivalue_tag(TagMap &tags, TagLowerIndex &lower_index, const std::string &key,
                                   const std::string &value) {
            if (key.empty() || value.size() > kMaxTagValueBytes) return false;
            auto append_value = [&value](std::string &ev) {
                if (ev.size() > kMaxTagValueBytes - 1u || value.size() > kMaxTagValueBytes - ev.size() - 1u)
                    return false;
                ev.push_back('\0');
                ev.append(value);
                return true;
            };
            std::string lk = to_lower_ascii(key);
            if (auto idx = lower_index.find(lk); idx != lower_index.end()) {
                return append_value(idx->second->second);
            }
            auto [it, inserted] = tags.emplace(key, value);
            bool const stored = inserted || append_value(it->second);
            lower_index.emplace(std::move(lk), it);
            return stored;
        }
        uint8_t flac_crc8(const uint8_t *data, size_t len) noexcept {
            uint8_t crc = 0u;
            for (size_t i = 0; i < len; ++i) {
                crc ^= data[i];
                for (int b = 0; b < 8; ++b) {
                    crc = static_cast<uint8_t>((crc & 0x80u) != 0u ? ((crc << 1) ^ 0x07u) : (crc << 1));
                }
            }
            return crc;
        }

        uint16_t flac_crc16(const uint8_t *data, size_t len) noexcept {
            uint16_t crc = 0u;
            for (size_t i = 0; i < len; ++i) {
                crc ^= static_cast<uint16_t>(static_cast<uint16_t>(data[i]) << 8);
                for (int b = 0; b < 8; ++b) {
                    crc = static_cast<uint16_t>((crc & 0x8000u) != 0u ? ((crc << 1) ^ 0x8005u) : (crc << 1));
                }
            }
            return crc;
        }

        class FlacBitReader {
          public:
            FlacBitReader(const uint8_t *data, size_t size) noexcept : data_(data), size_(size) {}

            size_t byte_pos() const noexcept { return byte_pos_; }
            void reset_at_byte(size_t p) noexcept {
                byte_pos_ = p;
                bit_off_ = 0;
            }

            uint64_t read_uint(int bits) {
                if (bits <= 0) return 0ULL;
                uint64_t val = 0ULL;
                int rem = bits;
                while (rem > 0) {
                    if (byte_pos_ >= size_) throw std::runtime_error("Unexpected EOF in FLAC bitstream");
                    int const avail = 8 - bit_off_;
                    int const take = std::min(rem, avail);
                    uint8_t const cur = data_[byte_pos_];
                    uint8_t const shifted = static_cast<uint8_t>(cur >> (avail - take));
                    uint8_t const mask = static_cast<uint8_t>((take == 8) ? 0xFFu : ((1u << take) - 1u));
                    val = (val << take) | static_cast<uint64_t>(shifted & mask);
                    bit_off_ += take;
                    if (bit_off_ == 8) {
                        bit_off_ = 0;
                        ++byte_pos_;
                    }
                    rem -= take;
                }
                return val;
            }

            int64_t read_sint(int bits) {
                if (bits <= 0) return 0LL;
                uint64_t const u = read_uint(bits);
                if (bits >= 64) return static_cast<int64_t>(u);
                uint64_t const sign_bit = 1ULL << (bits - 1);
                if ((u & sign_bit) != 0ULL) {
                    uint64_t const mask = ~((1ULL << bits) - 1ULL);
                    return static_cast<int64_t>(u | mask);
                }
                return static_cast<int64_t>(u);
            }

            uint32_t read_unary_zeros() {
                uint32_t q = 0u;
                while (true) {
                    if (byte_pos_ >= size_) throw std::runtime_error("Unexpected EOF in FLAC unary rice code");
                    if (bit_off_ == 0 && data_[byte_pos_] == 0u) {
                        q += 8u;
                        ++byte_pos_;
                        continue;
                    }
                    uint8_t const b = static_cast<uint8_t>((data_[byte_pos_] >> (7 - bit_off_)) & 1u);
                    ++bit_off_;
                    if (bit_off_ == 8) {
                        bit_off_ = 0;
                        ++byte_pos_;
                    }
                    if (b == 1u) return q;
                    ++q;
                }
            }

            void align_to_byte() {
                if (bit_off_ != 0) {
                    uint64_t const pad = read_uint(8 - bit_off_);
                    (void)pad;
                }
            }

            uint64_t read_utf8_uint() {
                if (byte_pos_ >= size_ || bit_off_ != 0) throw std::runtime_error("Misaligned FLAC UTF-8 integer");
                uint8_t const b0 = data_[byte_pos_++];
                if ((b0 & 0x80u) == 0u) return b0;
                int n_cont = 0;
                uint64_t val = 0ULL;
                if ((b0 & 0xE0u) == 0xC0u) {
                    n_cont = 1;
                    val = b0 & 0x1Fu;
                } else if ((b0 & 0xF0u) == 0xE0u) {
                    n_cont = 2;
                    val = b0 & 0x0Fu;
                } else if ((b0 & 0xF8u) == 0xF0u) {
                    n_cont = 3;
                    val = b0 & 0x07u;
                } else if ((b0 & 0xFCu) == 0xF8u) {
                    n_cont = 4;
                    val = b0 & 0x03u;
                } else if ((b0 & 0xFEu) == 0xFCu) {
                    n_cont = 5;
                    val = b0 & 0x01u;
                } else if (b0 == 0xFEu) {
                    n_cont = 6;
                    val = 0ULL;
                } else
                    throw std::runtime_error("Invalid FLAC UTF-8 frame/sample number");
                for (int i = 0; i < n_cont; ++i) {
                    if (byte_pos_ >= size_) throw std::runtime_error("Truncated FLAC UTF-8 integer");
                    uint8_t const bc = data_[byte_pos_++];
                    if ((bc & 0xC0u) != 0x80u) throw std::runtime_error("Invalid FLAC UTF-8 continuation byte");
                    val = (val << 6) | static_cast<uint64_t>(bc & 0x3Fu);
                }
                return val;
            }

          private:
            const uint8_t *data_ = nullptr;
            size_t size_ = 0;
            size_t byte_pos_ = 0;
            int bit_off_ = 0;
        };

        class FlacBitWriter {
          public:
            void reserve(size_t n) { buf_.reserve(n); }
            const std::vector<uint8_t> &bytes() const noexcept { return buf_; }
            size_t bit_size() const noexcept { return buf_.size() * 8u + static_cast<size_t>(bit_cnt_); }

            void write_uint(uint64_t v, int bits) {
                for (int i = bits - 1; i >= 0; --i) {
                    cur_ = static_cast<uint8_t>((cur_ << 1) | static_cast<uint8_t>((v >> i) & 1ULL));
                    ++bit_cnt_;
                    if (bit_cnt_ == 8) {
                        buf_.push_back(cur_);
                        cur_ = 0u;
                        bit_cnt_ = 0;
                    }
                }
            }

            void write_sint(int64_t v, int bits) {
                uint64_t const mask = (bits >= 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
                write_uint(static_cast<uint64_t>(v) & mask, bits);
            }

            void write_unary_zeros(uint32_t q) {
                while (q >= 8u && bit_cnt_ == 0) {
                    buf_.push_back(0u);
                    q -= 8u;
                }
                while (q >= 16u) {
                    write_uint(0ULL, 16);
                    q -= 16u;
                }
                if (q > 0u) write_uint(0ULL, static_cast<int>(q));
                write_uint(1ULL, 1);
            }

            void align_zero() {
                if (bit_cnt_ != 0) {
                    write_uint(0ULL, 8 - bit_cnt_);
                }
            }

            void write_utf8_uint(uint64_t v) {
                align_zero();
                if (v < 0x80ULL) {
                    buf_.push_back(static_cast<uint8_t>(v));
                } else if (v < 0x800ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xC0u | (v >> 6)));
                    buf_.push_back(static_cast<uint8_t>(0x80u | (v & 0x3Fu)));
                } else if (v < 0x10000ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xE0u | (v >> 12)));
                    buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> 6) & 0x3Fu)));
                    buf_.push_back(static_cast<uint8_t>(0x80u | (v & 0x3Fu)));
                } else if (v < 0x200000ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xF0u | (v >> 18)));
                    for (int s = 12; s >= 0; s -= 6) buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> s) & 0x3Fu)));
                } else if (v < 0x4000000ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xF8u | (v >> 24)));
                    for (int s = 18; s >= 0; s -= 6) buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> s) & 0x3Fu)));
                } else if (v < 0x80000000ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xFCu | (v >> 30)));
                    for (int s = 24; s >= 0; s -= 6) buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> s) & 0x3Fu)));
                } else {
                    buf_.push_back(0xFEu);
                    for (int s = 30; s >= 0; s -= 6) buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> s) & 0x3Fu)));
                }
            }

          private:
            std::vector<uint8_t> buf_;
            uint8_t cur_ = 0u;
            int bit_cnt_ = 0;
        };

        void flac_decode_residuals(FlacBitReader &br, uint32_t block_size, int pred_order, std::vector<int64_t> &s) {
            uint64_t const method = br.read_uint(2);
            if (method > 1ULL) throw std::runtime_error("Reserved FLAC residual coding method");
            int const param_bits = (method == 0ULL) ? 4 : 5;
            uint64_t const escape_code = (method == 0ULL) ? 15ULL : 31ULL;
            int const part_order = static_cast<int>(br.read_uint(4));
            uint32_t const num_parts = 1u << part_order;
            if ((block_size % num_parts) != 0u || (block_size >> part_order) < static_cast<uint32_t>(pred_order)) {
                throw std::runtime_error("Invalid FLAC partition order for block size");
            }
            uint32_t const part_samples = block_size >> part_order;
            uint32_t idx = static_cast<uint32_t>(pred_order);
            for (uint32_t p = 0; p < num_parts; ++p) {
                uint32_t const n_res = (p == 0u) ? (part_samples - static_cast<uint32_t>(pred_order)) : part_samples;
                uint64_t const rice_p = br.read_uint(param_bits);
                if (rice_p == escape_code) {
                    int const raw_bps = static_cast<int>(br.read_uint(5));
                    if (raw_bps == 0) {
                        for (uint32_t i = 0; i < n_res; ++i) s[idx++] = 0LL;
                    } else {
                        for (uint32_t i = 0; i < n_res; ++i) s[idx++] = br.read_sint(raw_bps);
                    }
                } else {
                    int const rp = static_cast<int>(rice_p);
                    for (uint32_t i = 0; i < n_res; ++i) {
                        uint64_t const q = br.read_unary_zeros();
                        uint64_t const r = (rp > 0) ? br.read_uint(rp) : 0ULL;
                        uint64_t const u = (q << rp) | r;
                        int64_t const sign_m = -static_cast<int64_t>(u & 1ULL);
                        s[idx++] = static_cast<int64_t>(u >> 1) ^ sign_m;
                    }
                }
            }
        }

        void flac_decode_subframe(FlacBitReader &br, uint32_t block_size, int sub_bps, std::vector<int64_t> &s) {
            s.assign(block_size, 0LL);
            if (br.read_uint(1) != 0ULL) throw std::runtime_error("Non-zero FLAC subframe padding bit");
            int const stype = static_cast<int>(br.read_uint(6));
            int wasted = 0;
            if (br.read_uint(1) != 0ULL) {
                uint32_t const wz = br.read_unary_zeros();
                if (wz >= static_cast<uint32_t>(sub_bps)) throw std::runtime_error("Invalid FLAC wasted-bits count");
                wasted = 1 + static_cast<int>(wz);
            }
            if (wasted >= sub_bps) throw std::runtime_error("Invalid FLAC wasted-bits count");
            int const eff_bps = sub_bps - wasted;
            constexpr int64_t kFlacSampleSafetyLimit = (1LL << 36);

            if (stype == 0) {
                int64_t const cval = br.read_sint(eff_bps);
                std::fill(s.begin(), s.end(), cval);
            } else if (stype == 1) {
                for (uint32_t i = 0; i < block_size; ++i) {
                    s[i] = br.read_sint(eff_bps);
                }
            } else if (stype >= 8 && stype <= 12) {
                int const order = stype - 8;
                if (block_size < static_cast<uint32_t>(order))
                    throw std::runtime_error("FLAC FIXED order exceeds block size");
                for (int i = 0; i < order; ++i) s[static_cast<size_t>(i)] = br.read_sint(eff_bps);
                flac_decode_residuals(br, block_size, order, s);
                for (uint32_t i = static_cast<uint32_t>(order); i < block_size; ++i) {
                    takx::Int128 acc(s[i]);
                    if (order == 1) {
                        acc += takx::Int128(s[i - 1u]);
                    } else if (order == 2) {
                        acc.add_mul(2LL, s[i - 1u]);
                        acc.add_mul(-1LL, s[i - 2u]);
                    } else if (order == 3) {
                        acc.add_mul(3LL, s[i - 1u]);
                        acc.add_mul(-3LL, s[i - 2u]);
                        acc += takx::Int128(s[i - 3u]);
                    } else if (order == 4) {
                        acc.add_mul(4LL, s[i - 1u]);
                        acc.add_mul(-6LL, s[i - 2u]);
                        acc.add_mul(4LL, s[i - 3u]);
                        acc.add_mul(-1LL, s[i - 4u]);
                    }
                    if (acc.exceeds_abs_limit(kFlacSampleSafetyLimit)) {
                        throw std::runtime_error("FLAC FIXED predictor sample overflow");
                    }
                    s[i] = acc.to_i64();
                }
            } else if (stype >= 32 && stype <= 63) {
                int const order = (stype & 31) + 1;
                if (block_size < static_cast<uint32_t>(order))
                    throw std::runtime_error("FLAC LPC order exceeds block size");
                for (int i = 0; i < order; ++i) s[static_cast<size_t>(i)] = br.read_sint(eff_bps);
                int const qlp_prec = static_cast<int>(br.read_uint(4)) + 1;
                if (qlp_prec == 16) throw std::runtime_error("Invalid FLAC QLP precision 0b1111");
                int const qlp_shift = static_cast<int>(br.read_sint(5));
                if (qlp_shift < 0 || qlp_shift > 31) throw std::runtime_error("Invalid negative FLAC QLP shift");
                int64_t coeffs[32]{};
                for (int i = 0; i < order; ++i) coeffs[i] = br.read_sint(qlp_prec);
                flac_decode_residuals(br, block_size, order, s);
                for (uint32_t i = static_cast<uint32_t>(order); i < block_size; ++i) {
                    takx::Int128 sum(0LL);
                    for (int k = 0; k < order; ++k) {
                        sum.add_mul(coeffs[k], s[i - 1u - static_cast<uint32_t>(k)]);
                    }
                    takx::Int128 const total = takx::Int128(s[i]) + sum.shr(qlp_shift);
                    if (total.exceeds_abs_limit(kFlacSampleSafetyLimit)) {
                        throw std::runtime_error("FLAC LPC predictor sample overflow");
                    }
                    s[i] = total.to_i64();
                }
            } else {
                throw std::runtime_error("Reserved FLAC subframe type");
            }

            if (wasted > 0) {
                for (uint32_t i = 0; i < block_size; ++i) {
                    s[i] = static_cast<int64_t>(static_cast<uint64_t>(s[i]) << wasted);
                }
            }
        }

    } // namespace

    bool store_flac_picture(std::map<std::string, std::string> &tags, std::span<const uint8_t> block) {
        if (block.size() > kMaxFlacPictureRawBytes) return false;
        std::string const text = base64_encode(block);
        auto const it = tags.find("METADATA_BLOCK_PICTURE");
        if (it == tags.end()) {
            tags.emplace("METADATA_BLOCK_PICTURE", text);
            return true;
        }
        if (text.size() + 1u > kMaxTagValueBytes - it->second.size()) return false;
        it->second += '\0' + text;
        return true;
    }

    // Validates exact RFC 9639 section 8.7 METADATA_BLOCK_CUESHEET framing without overflow.
    bool is_valid_flac_cuesheet_block(std::span<const uint8_t> data) noexcept {
        if (data.size() < 396u || data.size() > kMaxFlacPictureRawBytes) return false;
        uint8_t const num_tracks = data[395];
        if (num_tracks == 0u) return false;
        size_t off = 396u;
        for (uint32_t ti = 0u; ti < num_tracks; ++ti) {
            if (data.size() - off < 36u) return false;
            uint8_t const num_indices = data[off + 35u];
            off += 36u;
            size_t const idx_bytes = static_cast<size_t>(num_indices) * 12u;
            if (idx_bytes > data.size() - off) return false;
            off += idx_bytes;
        }
        return off == data.size();
    }

    static void throw_if_cancelled(const std::atomic<bool> *cancel) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) throw std::runtime_error("interrupted");
    }

    DecodedAudio decode_flac_bytes(const uint8_t *data, size_t size, const std::atomic<bool> *cancel,
                                   size_t expected_bytes, bool check_declared_samples) {
        takx::ByteReader mr(data, size);
        // Skip optional prepended ID3v2 header present in some wild FLAC files.
        if (mr.has(10u) && mr.match_bytes("ID3", 3u)) {
            uint32_t const id3_sz =
                ((static_cast<uint32_t>(data[6] & 0x7Fu) << 21) | (static_cast<uint32_t>(data[7] & 0x7Fu) << 14) |
                 (static_cast<uint32_t>(data[8] & 0x7Fu) << 7) | static_cast<uint32_t>(data[9] & 0x7Fu)) +
                10u + (((data[5] & 0x10u) != 0u) ? 10u : 0u);
            if (id3_sz < size) mr.seek(id3_sz, "Invalid ID3v2 header size");
        }
        if (!mr.match_bytes("fLaC", 4u)) {
            throw std::runtime_error("Invalid FLAC stream marker (expected fLaC)");
        }
        mr.skip(4u, "Invalid FLAC stream marker (expected fLaC)");

        bool got_streaminfo = false;
        bool seen_cuesheet = false;
        uint32_t si_sr = 0u;
        uint16_t si_ch = 0u, si_bps = 0u;
        uint64_t si_total_samples = 0ULL;
        std::array<uint8_t, 16> si_md5{};
        DecodedAudio out;
        TagLowerIndex tag_lower_index;

        bool is_last_meta = false;
        while (!is_last_meta) {
            if (!mr.has(4u)) throw std::runtime_error("Truncated FLAC metadata block header");
            uint8_t const mh = mr.read_u8("Truncated FLAC metadata block header");
            is_last_meta = ((mh & 0x80u) != 0u);
            uint8_t const btype = static_cast<uint8_t>(mh & 0x7Fu);
            if (btype == 127u) throw std::runtime_error("Invalid FLAC metadata block type 127");
            uint32_t const blen = mr.read_u24_be("Truncated FLAC metadata block header");
            if (!mr.has(static_cast<size_t>(blen))) throw std::runtime_error("Truncated FLAC metadata block payload");
            auto bspan = mr.read_span(static_cast<size_t>(blen), "Truncated FLAC metadata block payload");

            if (btype == 0u) {
                if (bspan.size() < 34u) throw std::runtime_error("Invalid FLAC STREAMINFO length");
                uint64_t const x = rd_be64(bspan.data() + 10u);
                si_sr = static_cast<uint32_t>((x >> 44) & 0xFFFFFULL);
                si_ch = static_cast<uint16_t>(((x >> 41) & 0x7ULL) + 1ULL);
                si_bps = static_cast<uint16_t>(((x >> 36) & 0x1FULL) + 1ULL);
                si_total_samples = x & 0xFFFFFFFFFULL;
                std::memcpy(si_md5.data(), bspan.data() + 18u, 16u);
                got_streaminfo = true;
            } else if (btype == 4u && bspan.size() >= 8u) {
                takx::ByteReader vr(bspan);
                uint32_t const vlen = vr.read_u32_le("Truncated FLAC Vorbis vendor");
                if (vr.has(static_cast<size_t>(vlen))) {
                    vr.skip(static_cast<size_t>(vlen), "Truncated FLAC Vorbis vendor");
                    if (vr.has(4u)) {
                        uint32_t const ncomm = vr.read_u32_le("Truncated FLAC Vorbis comment count");
                        for (uint32_t ci = 0; ci < ncomm && vr.has(4u); ++ci) {
                            uint32_t const clen = vr.read_u32_le("Truncated FLAC Vorbis comment length");
                            if (!vr.has(static_cast<size_t>(clen))) break;
                            std::string kv = vr.read_string(static_cast<size_t>(clen), "Truncated FLAC Vorbis comment");
                            size_t const eq = kv.find('=');
                            if (eq != std::string::npos && eq > 0u) {
                                append_multivalue_tag(out.tags, tag_lower_index, kv.substr(0u, eq), kv.substr(eq + 1u));
                            }
                        }
                    }
                }
            } else if (btype == 5u) {
                if (!seen_cuesheet && is_valid_flac_cuesheet_block(bspan)) {
                    seen_cuesheet = true;
                    append_multivalue_tag(out.tags, tag_lower_index, "METADATA_BLOCK_CUESHEET", base64_encode(bspan));
                }
            } else if (btype == 6u) {
                if (FlacPicture picture; parse_flac_picture_block(bspan, picture)) {
                    if (bspan.size() > kMaxFlacPictureRawBytes ||
                        !append_multivalue_tag(out.tags, tag_lower_index, "METADATA_BLOCK_PICTURE",
                                               base64_encode(bspan))) {
                        out.dropped_picture_sizes.push_back(bspan.size());
                    }
                }
            }
        }
        size_t const off = mr.pos();
        if (!got_streaminfo || si_ch == 0u || si_bps < 4u || si_bps > 32u) {
            throw std::runtime_error("Missing or invalid FLAC STREAMINFO");
        }
        if (si_sr == 0u) {
            throw std::runtime_error("Unsupported FLAC STREAMINFO sample rate 0");
        }

        uint16_t const md5_bytes = static_cast<uint16_t>((si_bps + 7u) / 8u);
        uint16_t const wav_bytes = (si_bps <= 8u) ? 1u : ((si_bps <= 16u) ? 2u : ((si_bps <= 24u) ? 3u : 4u));
        int const wav_shift = static_cast<int>(wav_bytes * 8u) - static_cast<int>(si_bps);
        out.sample_rate = si_sr;
        out.channels = si_ch;
        out.kind = (wav_bytes == 1u)
                       ? PcmKind::Int8
                       : ((wav_bytes == 2u) ? PcmKind::Int16 : ((wav_bytes == 3u) ? PcmKind::Int24 : PcmKind::Int32));
        if (si_total_samples > 0ULL) {
            constexpr uint64_t kMaxInitialReserve = 64ULL * 1024ULL * 1024ULL;
            uint64_t const frame_bytes = static_cast<uint64_t>(si_ch) * static_cast<uint64_t>(wav_bytes);
            uint64_t const input_cap =
                std::max<uint64_t>(expected_bytes, (static_cast<uint64_t>(size) <= kMaxInitialReserve / 16ULL)
                                                       ? (static_cast<uint64_t>(size) * 16ULL)
                                                       : kMaxInitialReserve);
            uint64_t const wanted =
                (si_total_samples <= input_cap / frame_bytes) ? (si_total_samples * frame_bytes) : input_cap;
            out.wav_pcm.reserve(static_cast<size_t>(wanted));
        }

        takx::Md5 md5;
        bool const has_md5 = std::any_of(si_md5.begin(), si_md5.end(), [](uint8_t b) { return b != 0u; });
        auto const is_whole = [&] {
            takx::Md5 so_far = md5;
            so_far.finalize();
            return has_md5 && so_far.digest() == si_md5;
        };
        std::vector<uint8_t> md5_frame_buf;
        std::vector<std::vector<int64_t>> ch_buf(si_ch);

        FlacBitReader br(data, size);
        br.reset_at_byte(off);
        uint64_t total_decoded = 0ULL;

        while (br.byte_pos() < size) {
            throw_if_cancelled(cancel);
            // Skip any trailing zero padding or APE/ID3 tags at EOF if present
            size_t const frame_start = br.byte_pos();
            if (frame_start + 6u > size) break;
            if (data[frame_start] != 0xFFu || (data[frame_start + 1u] & 0xFCu) != 0xF8u) {
                if (total_decoded > 0ULL &&
                    (si_total_samples == 0ULL || total_decoded >= si_total_samples || is_whole())) {
                    break;
                }
                throw std::runtime_error("Lost FLAC frame sync");
            }
            uint8_t const b2 = data[frame_start + 2u];
            uint8_t const b3 = data[frame_start + 3u];
            uint8_t const bs_code = static_cast<uint8_t>((b2 >> 4) & 0x0Fu);
            uint8_t const sr_code = static_cast<uint8_t>(b2 & 0x0Fu);
            uint8_t const ch_assign = static_cast<uint8_t>((b3 >> 4) & 0x0Fu);
            uint8_t const bps_code = static_cast<uint8_t>((b3 >> 1) & 0x07u);

            br.reset_at_byte(frame_start + 4u);
            (void)br.read_utf8_uint();

            uint32_t block_size = 0u;
            if (bs_code == 1u)
                block_size = 192u;
            else if (bs_code >= 2u && bs_code <= 5u)
                block_size = 576u << (bs_code - 2u);
            else if (bs_code == 6u)
                block_size = static_cast<uint32_t>(br.read_uint(8)) + 1u;
            else if (bs_code == 7u)
                block_size = static_cast<uint32_t>(br.read_uint(16)) + 1u;
            else if (bs_code >= 8u)
                block_size = 256u << (bs_code - 8u);

            if (sr_code == 12u)
                (void)br.read_uint(8);
            else if (sr_code == 13u || sr_code == 14u)
                (void)br.read_uint(16);

            size_t const hdr_len = br.byte_pos() - frame_start;
            uint8_t const expected_crc8 = static_cast<uint8_t>(br.read_uint(8));
            if (flac_crc8(data + frame_start, hdr_len) != expected_crc8) {
                throw std::runtime_error("FLAC frame header CRC-8 mismatch");
            }

            if (bs_code == 0u || sr_code == 15u || ch_assign > 10u || (b3 & 1u) != 0u) {
                throw std::runtime_error("Invalid FLAC frame header fields");
            }

            uint16_t const f_ch = (ch_assign < 8u) ? static_cast<uint16_t>(ch_assign + 1u) : 2u;
            if (f_ch != si_ch) throw std::runtime_error("FLAC frame channel count mismatch");

            uint16_t f_bps = si_bps;
            if (bps_code == 1u)
                f_bps = 8u;
            else if (bps_code == 2u)
                f_bps = 12u;
            else if (bps_code == 4u)
                f_bps = 16u;
            else if (bps_code == 5u)
                f_bps = 20u;
            else if (bps_code == 6u)
                f_bps = 24u;
            else if (bps_code == 7u)
                f_bps = 32u;
            else if (bps_code != 0u)
                throw std::runtime_error("Reserved FLAC sample size code");

            for (uint16_t c = 0; c < f_ch; ++c) {
                int sub_bps = static_cast<int>(f_bps);
                if ((ch_assign == 8u && c == 1u) || (ch_assign == 9u && c == 0u) || (ch_assign == 10u && c == 1u)) {
                    ++sub_bps;
                }
                flac_decode_subframe(br, block_size, sub_bps, ch_buf[c]);
            }

            br.align_to_byte();
            size_t const body_end = br.byte_pos();
            uint16_t const expected_crc16 = static_cast<uint16_t>(br.read_uint(16));
            if (flac_crc16(data + frame_start, body_end - frame_start) != expected_crc16) {
                throw std::runtime_error("FLAC frame footer CRC-16 mismatch");
            }

            if (ch_assign == 8u) {
                for (uint32_t i = 0; i < block_size; ++i) ch_buf[1][i] = ch_buf[0][i] - ch_buf[1][i];
            } else if (ch_assign == 9u) {
                for (uint32_t i = 0; i < block_size; ++i) ch_buf[0][i] = ch_buf[1][i] + ch_buf[0][i];
            } else if (ch_assign == 10u) {
                for (uint32_t i = 0; i < block_size; ++i) {
                    int64_t const side = ch_buf[1][i];
                    int64_t const mid = static_cast<int64_t>(static_cast<uint64_t>(ch_buf[0][i]) << 1) | (side & 1LL);
                    ch_buf[0][i] = (mid + side) >> 1;
                    ch_buf[1][i] = (mid - side) >> 1;
                }
            }

            md5_frame_buf.resize(static_cast<size_t>(block_size) * f_ch * md5_bytes);
            size_t const wav_base = out.wav_pcm.size();
            out.wav_pcm.resize(wav_base + static_cast<size_t>(block_size) * f_ch * wav_bytes);
            uint8_t *mp = md5_frame_buf.data();
            uint8_t *wp = out.wav_pcm.data() + wav_base;

            for (uint32_t i = 0; i < block_size; ++i) {
                for (uint16_t c = 0; c < f_ch; ++c) {
                    int64_t const s = ch_buf[c][i];
                    uint32_t const mu = static_cast<uint32_t>(s);
                    for (uint16_t b = 0; b < md5_bytes; ++b) {
                        *mp++ = static_cast<uint8_t>((mu >> (b * 8u)) & 0xFFu);
                    }
                    int64_t const ws =
                        (wav_shift > 0) ? static_cast<int64_t>(static_cast<uint64_t>(s) << wav_shift) : s;
                    if (wav_bytes == 1u) {
                        *wp++ = static_cast<uint8_t>(ws + 128LL);
                    } else if (wav_bytes == 2u) {
                        wr_le16(wp, static_cast<uint16_t>(static_cast<int16_t>(ws)));
                        wp += 2;
                    } else if (wav_bytes == 3u) {
                        uint32_t const wu = static_cast<uint32_t>(ws);
                        wp[0] = static_cast<uint8_t>(wu & 0xFFu);
                        wp[1] = static_cast<uint8_t>((wu >> 8) & 0xFFu);
                        wp[2] = static_cast<uint8_t>((wu >> 16) & 0xFFu);
                        wp += 3;
                    } else {
                        wr_le32(wp, static_cast<uint32_t>(ws));
                        wp += 4;
                    }
                }
            }
            md5.update(md5_frame_buf.data(), md5_frame_buf.size());
            total_decoded += block_size;
        }

        if (has_md5 && !is_whole()) {
            throw std::runtime_error("FLAC STREAMINFO MD5 verification failed");
        }
        if (check_declared_samples && si_total_samples > 0ULL && total_decoded != si_total_samples) {
            if (!has_md5) throw std::runtime_error("FLAC decoded sample count does not match STREAMINFO total");
            out.warning = "its header declares " + std::to_string(si_total_samples) + " samples and it holds " +
                          std::to_string(total_decoded) + "; its MD5 shows that this is all of its audio";
        }
        out.num_frames = total_decoded;
        return out;
    }

    static std::string hex_bytes(const uint8_t *bytes, size_t n) {
        static constexpr char kDigits[] = "0123456789abcdef";
        std::string text;
        for (size_t i = 0; i < n; ++i) {
            text.push_back(kDigits[bytes[i] >> 4]);
            text.push_back(kDigits[bytes[i] & 0x0Fu]);
        }
        return text;
    }

    bool probe_flac_header(const std::string &path, AudioStreamHeader &out) {
        out = AudioStreamHeader{};
        std::ifstream ifs(path_from_utf8(path), std::ios::binary);
        if (!ifs) return false;
        uint8_t head[10]{};
        ifs.read(reinterpret_cast<char *>(head), 10);
        if (ifs.gcount() < 10) return false;
        std::streamoff start_off = 0;
        if (std::memcmp(head, "ID3", 3) == 0) {
            uint32_t const id3_sz =
                ((static_cast<uint32_t>(head[6] & 0x7Fu) << 21) | (static_cast<uint32_t>(head[7] & 0x7Fu) << 14) |
                 (static_cast<uint32_t>(head[8] & 0x7Fu) << 7) | static_cast<uint32_t>(head[9] & 0x7Fu)) +
                10u + (((head[5] & 0x10u) != 0u) ? 10u : 0u);
            start_off = static_cast<std::streamoff>(id3_sz);
        }
        ifs.seekg(start_off, std::ios::beg);
        if (!ifs) return false;
        uint8_t buf[42]{};
        ifs.read(reinterpret_cast<char *>(buf), static_cast<std::streamsize>(sizeof(buf)));
        if (ifs.gcount() != static_cast<std::streamsize>(sizeof(buf))) return false;
        if (std::memcmp(buf, "fLaC", 4) != 0) return false;
        if ((buf[4] & 0x7Fu) != 0u) return false;
        uint32_t const blen = (static_cast<uint32_t>(buf[5]) << 16) | (static_cast<uint32_t>(buf[6]) << 8) |
                              static_cast<uint32_t>(buf[7]);
        if (blen < 34u) return false;
        uint64_t const x = rd_be64(buf + 18u);
        uint32_t const sr = static_cast<uint32_t>((x >> 44) & 0xFFFFFULL);
        uint16_t const ch = static_cast<uint16_t>(((x >> 41) & 0x7ULL) + 1ULL);
        uint16_t const bps = static_cast<uint16_t>(((x >> 36) & 0x1FULL) + 1ULL);
        if (sr == 0u || ch == 0u || bps < 4u || bps > 32u) return false;
        out.valid = true;
        out.sample_rate = sr;
        out.channels = ch;
        out.bits_per_sample = (bps <= 8u) ? 8u : ((bps <= 16u) ? 16u : ((bps <= 24u) ? 24u : 32u));
        out.is_float = false;
        if (std::any_of(buf + 26, buf + 42, [](uint8_t b) { return b != 0u; })) {
            out.frames = x & 0xFFFFFFFFFULL;
            out.audio_md5 = hex_bytes(buf + 26, 16u);
            // FLAC hashes signed samples of 8 bits, and samples of 12 or 20 bits without the shift.
            out.md5_as_wav = bps == 16u || bps == 24u || bps == 32u;
        }
        return true;
    }

    namespace {

        void flac_encode_rice_partitioned(FlacBitWriter &bw, const int64_t *res, uint32_t block_size, int pred_order,
                                          int max_porder) {
            int best_po = 0;
            int best_method = 0;
            uint64_t best_bits = UINT64_MAX;
            std::vector<int> best_params;

            for (int po = 0; po <= max_porder; ++po) {
                uint32_t const nparts = 1u << po;
                if ((block_size % nparts) != 0u) continue;
                uint32_t const psamp = block_size >> po;
                if (psamp <= static_cast<uint32_t>(pred_order)) break;

                std::vector<int> params(nparts, 0);
                int need_method = 0;
                uint64_t tot_bits = 6ULL;
                uint32_t r_off = 0u;
                bool ok = true;

                for (uint32_t p = 0; p < nparts; ++p) {
                    uint32_t const cnt = (p == 0u) ? (psamp - static_cast<uint32_t>(pred_order)) : psamp;
                    uint64_t sum_u = 0ULL;
                    uint64_t max_u = 0ULL;
                    for (uint32_t i = 0; i < cnt; ++i) {
                        int64_t const v = res[r_off + i];
                        uint64_t const u = (v >= 0LL) ? (static_cast<uint64_t>(v) << 1)
                                                      : ((static_cast<uint64_t>(-(v + 1LL)) << 1) | 1ULL);
                        sum_u += u;
                        if (u > max_u) max_u = u;
                    }
                    int k = 0;
                    if (cnt > 0u && sum_u > cnt) {
                        uint64_t const mean = sum_u / cnt;
                        k = std::clamp(63 - std::countl_zero(mean | 1ULL), 0, 30);
                    }
                    // Check k-1, k, k+1 cleanly against quotient overflow
                    int best_k = k;
                    uint64_t best_pbits = UINT64_MAX;
                    for (int cand = std::max(0, k - 1); cand <= std::min(30, k + 2); ++cand) {
                        if ((max_u >> cand) > 32768ULL) continue;
                        uint64_t pbits = 0ULL;
                        for (uint32_t i = 0; i < cnt; ++i) {
                            int64_t const v = res[r_off + i];
                            uint64_t const u = (v >= 0LL) ? (static_cast<uint64_t>(v) << 1)
                                                          : ((static_cast<uint64_t>(-(v + 1LL)) << 1) | 1ULL);
                            pbits += (u >> cand) + 1ULL + static_cast<uint64_t>(cand);
                        }
                        if (pbits < best_pbits) {
                            best_pbits = pbits;
                            best_k = cand;
                        }
                    }
                    if (best_pbits == UINT64_MAX) {
                        ok = false;
                        break;
                    }
                    if (best_k >= 15) need_method = 1;
                    params[p] = best_k;
                    tot_bits += best_pbits;
                    r_off += cnt;
                }
                if (!ok) continue;
                tot_bits += static_cast<uint64_t>(nparts) * (need_method == 0 ? 4ULL : 5ULL);
                if (tot_bits < best_bits) {
                    best_bits = tot_bits;
                    best_po = po;
                    best_method = need_method;
                    best_params = std::move(params);
                }
            }

            if (best_bits == UINT64_MAX) {
                // Escape partition fallback (method 1, order 0, escape 31, raw 31-bit or 0-bit)
                bw.write_uint(1ULL, 2);
                bw.write_uint(0ULL, 4);
                bw.write_uint(31ULL, 5);
                uint32_t const cnt = block_size - static_cast<uint32_t>(pred_order);
                int need_b = 0;
                for (uint32_t i = 0; i < cnt; ++i) {
                    int64_t const v = res[i];
                    uint64_t const mag = (v < 0LL) ? static_cast<uint64_t>(~v) : static_cast<uint64_t>(v);
                    int const b = (mag == 0ULL) ? 1 : (65 - std::countl_zero(mag));
                    if (b > need_b) need_b = b;
                }
                need_b = std::min(need_b, 31);
                bw.write_uint(static_cast<uint64_t>(need_b), 5);
                for (uint32_t i = 0; i < cnt; ++i) bw.write_sint(res[i], need_b);
                return;
            }

            int const pbits = (best_method == 0) ? 4 : 5;
            bw.write_uint(static_cast<uint64_t>(best_method), 2);
            bw.write_uint(static_cast<uint64_t>(best_po), 4);
            uint32_t const nparts = 1u << best_po;
            uint32_t const psamp = block_size >> best_po;
            uint32_t r_off = 0u;
            for (uint32_t p = 0; p < nparts; ++p) {
                uint32_t const cnt = (p == 0u) ? (psamp - static_cast<uint32_t>(pred_order)) : psamp;
                int const rp = best_params[p];
                bw.write_uint(static_cast<uint64_t>(rp), pbits);
                uint64_t const rmask = (rp > 0) ? ((1ULL << rp) - 1ULL) : 0ULL;
                for (uint32_t i = 0; i < cnt; ++i) {
                    int64_t const v = res[r_off + i];
                    uint64_t const u = (v >= 0LL) ? (static_cast<uint64_t>(v) << 1)
                                                  : ((static_cast<uint64_t>(-(v + 1LL)) << 1) | 1ULL);
                    bw.write_unary_zeros(static_cast<uint32_t>(u >> rp));
                    if (rp > 0) bw.write_uint(u & rmask, rp);
                }
                r_off += cnt;
            }
        }

        FlacBitWriter flac_encode_best_subframe(const std::vector<int64_t> &raw_s, int sub_bps, int preset) {
            uint32_t const n = static_cast<uint32_t>(raw_s.size());
            bool all_eq = true;
            for (uint32_t i = 1; i < n; ++i) {
                if (raw_s[i] != raw_s[0]) {
                    all_eq = false;
                    break;
                }
            }
            if (all_eq) {
                FlacBitWriter bw;
                bw.write_uint(0ULL, 1);
                bw.write_uint(0ULL, 6); // CONSTANT
                bw.write_uint(0ULL, 1);
                bw.write_sint(raw_s[0], sub_bps);
                return bw;
            }

            uint64_t or_all = 0ULL;
            for (uint32_t i = 0; i < n; ++i) or_all |= static_cast<uint64_t>(raw_s[i]);
            int wasted = 0;
            if (or_all != 0ULL) {
                wasted = std::min(std::countr_zero(or_all), sub_bps - 2);
            }
            int const eff_bps = sub_bps - wasted;
            std::vector<int64_t> s(n);
            for (uint32_t i = 0; i < n; ++i) s[i] = raw_s[i] >> wasted;

            auto write_sub_hdr = [&](FlacBitWriter &bw, int stype_code) {
                bw.write_uint(0ULL, 1);
                bw.write_uint(static_cast<uint64_t>(stype_code), 6);
                if (wasted > 0) {
                    bw.write_uint(1ULL, 1);
                    bw.write_unary_zeros(static_cast<uint32_t>(wasted - 1));
                } else {
                    bw.write_uint(0ULL, 1);
                }
            };

            // Verbatim upper bound
            FlacBitWriter best_bw;
            write_sub_hdr(best_bw, 1);
            for (uint32_t i = 0; i < n; ++i) best_bw.write_sint(s[i], eff_bps);

            int const max_po = (preset >= 3) ? 6 : ((preset >= 1) ? 5 : 3);
            std::vector<int64_t> res(n);

            // Evaluate FIXED orders 0..4
            int best_fixed_ord = 0;
            uint64_t best_fixed_l1 = UINT64_MAX;
            for (int ord = 0; ord <= 4 && n > static_cast<uint32_t>(ord); ++ord) {
                uint64_t l1 = 0ULL;
                bool ovf = false;
                for (uint32_t i = static_cast<uint32_t>(ord); i < n; ++i) {
                    int64_t pred = 0LL;
                    if (ord == 1)
                        pred = s[i - 1u];
                    else if (ord == 2)
                        pred = 2LL * s[i - 1u] - s[i - 2u];
                    else if (ord == 3)
                        pred = 3LL * s[i - 1u] - 3LL * s[i - 2u] + s[i - 3u];
                    else if (ord == 4)
                        pred = 4LL * s[i - 1u] - 6LL * s[i - 2u] + 4LL * s[i - 3u] - s[i - 4u];
                    int64_t const r = s[i] - pred;
                    uint64_t const a = (r < 0LL) ? static_cast<uint64_t>(-r) : static_cast<uint64_t>(r);
                    if (a >= (1ULL << 31)) {
                        ovf = true;
                        break;
                    }
                    l1 += a;
                }
                if (!ovf && l1 < best_fixed_l1) {
                    best_fixed_l1 = l1;
                    best_fixed_ord = ord;
                }
            }
            if (best_fixed_l1 != UINT64_MAX) {
                int const ord = best_fixed_ord;
                uint32_t const cnt = n - static_cast<uint32_t>(ord);
                for (uint32_t i = 0; i < cnt; ++i) {
                    uint32_t const idx = i + static_cast<uint32_t>(ord);
                    int64_t pred = 0LL;
                    if (ord == 1)
                        pred = s[idx - 1u];
                    else if (ord == 2)
                        pred = 2LL * s[idx - 1u] - s[idx - 2u];
                    else if (ord == 3)
                        pred = 3LL * s[idx - 1u] - 3LL * s[idx - 2u] + s[idx - 3u];
                    else if (ord == 4)
                        pred = 4LL * s[idx - 1u] - 6LL * s[idx - 2u] + 4LL * s[idx - 3u] - s[idx - 4u];
                    res[i] = s[idx] - pred;
                }
                FlacBitWriter fbw;
                write_sub_hdr(fbw, 8 + ord);
                for (int i = 0; i < ord; ++i) fbw.write_sint(s[static_cast<size_t>(i)], eff_bps);
                flac_encode_rice_partitioned(fbw, res.data(), n, ord, max_po);
                if (fbw.bit_size() < best_bw.bit_size()) best_bw = std::move(fbw);
            }

            // Evaluate Autocorrelation Levinson-Durbin QLP LPC (order 8 and 12) when preset >= 1
            if (preset >= 1 && n >= 64u) {
                constexpr int kMaxOrd = 12;
                int const max_lpc = (preset >= 3) ? 12 : 8;
                double r_ac[kMaxOrd + 1]{};
                for (int lag = 0; lag <= max_lpc; ++lag) {
                    double acc = 0.0;
                    for (uint32_t i = static_cast<uint32_t>(lag); i < n; ++i) {
                        acc += static_cast<double>(s[i]) * static_cast<double>(s[i - static_cast<uint32_t>(lag)]);
                    }
                    r_ac[lag] = acc;
                }
                if (r_ac[0] > 1.0) {
                    double lpc[kMaxOrd + 1][kMaxOrd + 1]{};
                    double err = r_ac[0];
                    bool lpc_ok = true;
                    for (int m = 1; m <= max_lpc; ++m) {
                        double num = r_ac[m];
                        for (int j = 1; j < m; ++j) num -= lpc[m - 1][j] * r_ac[m - j];
                        double const k_ref = num / err;
                        if (!std::isfinite(k_ref) || std::abs(k_ref) >= 0.999999) {
                            lpc_ok = false;
                            break;
                        }
                        lpc[m][m] = k_ref;
                        for (int j = 1; j < m; ++j) lpc[m][j] = lpc[m - 1][j] - k_ref * lpc[m - 1][m - j];
                        err *= (1.0 - k_ref * k_ref);
                        if (err <= 1e-9) break;
                    }
                    int const cand_orders[2] = {8, 12};
                    int const n_cand = (preset >= 3) ? 2 : 1;
                    for (int ci = 0; ci < n_cand && lpc_ok; ++ci) {
                        int const ord = cand_orders[ci];
                        double max_c = 0.0;
                        for (int k = 1; k <= ord; ++k) max_c = std::max(max_c, std::abs(lpc[ord][k]));
                        if (max_c < 1e-6) continue;
                        constexpr int kQlpPrec = 12;
                        int qlp_shift = 10;
                        while (qlp_shift > 0 && max_c * static_cast<double>(1 << qlp_shift) >= 2047.0) --qlp_shift;
                        int64_t qcoeff[12]{};
                        for (int k = 0; k < ord; ++k) {
                            long long const q = std::llround(lpc[ord][k + 1] * static_cast<double>(1 << qlp_shift));
                            qcoeff[k] = std::clamp<int64_t>(q, -2048LL, 2047LL);
                        }
                        bool ovf = false;
                        uint32_t const cnt = n - static_cast<uint32_t>(ord);
                        for (uint32_t i = 0; i < cnt; ++i) {
                            uint32_t const idx = i + static_cast<uint32_t>(ord);
                            int64_t sum = 0LL;
                            for (int k = 0; k < ord; ++k) sum += qcoeff[k] * s[idx - 1u - static_cast<uint32_t>(k)];
                            int64_t const rv = s[idx] - (sum >> qlp_shift);
                            uint64_t const a = (rv < 0LL) ? static_cast<uint64_t>(-rv) : static_cast<uint64_t>(rv);
                            if (a >= (1ULL << 31)) {
                                ovf = true;
                                break;
                            }
                            res[i] = rv;
                        }
                        if (ovf) continue;
                        FlacBitWriter lbw;
                        write_sub_hdr(lbw, 32 + (ord - 1));
                        for (int i = 0; i < ord; ++i) lbw.write_sint(s[static_cast<size_t>(i)], eff_bps);
                        lbw.write_uint(static_cast<uint64_t>(kQlpPrec - 1), 4);
                        lbw.write_sint(qlp_shift, 5);
                        for (int k = 0; k < ord; ++k) lbw.write_sint(qcoeff[k], kQlpPrec);
                        flac_encode_rice_partitioned(lbw, res.data(), n, ord, max_po);
                        if (lbw.bit_size() < best_bw.bit_size()) best_bw = std::move(lbw);
                    }
                }
            }
            return best_bw;
        }

        // The metadata blocks after STREAMINFO, the last of them marked as the last. Empty when there are no tags.
        std::vector<uint8_t> flac_tag_blocks(const std::map<std::string, std::string> &tags) {
            struct MetaBlock {
                uint8_t type = 0u;
                std::vector<uint8_t> payload;
            };
            std::vector<std::string> vc_entries;
            std::vector<uint8_t> cuesheet_block;
            std::vector<std::vector<uint8_t>> picture_blocks;
            for (const auto &[k, v] : tags) {
                if (k.empty() || k.find('=') != std::string::npos) continue;
                bool const is_pic = ieq_ascii(k, "METADATA_BLOCK_PICTURE");
                bool const is_cue = ieq_ascii(k, "METADATA_BLOCK_CUESHEET");
                for (const auto &part : split_multivalue(v)) {
                    if (is_pic) {
                        std::vector<uint8_t> raw_pic;
                        FlacPicture picture;
                        if (base64_decode(part, raw_pic) && parse_flac_picture_block(raw_pic, picture)) {
                            picture_blocks.push_back(std::move(raw_pic));
                            continue;
                        }
                    } else if (is_cue) {
                        std::vector<uint8_t> raw_cue;
                        if (base64_decode(part, raw_cue) && is_valid_flac_cuesheet_block(raw_cue)) {
                            if (cuesheet_block.empty()) {
                                cuesheet_block = std::move(raw_cue);
                            }
                            continue;
                        }
                    }
                    std::string entry;
                    entry.reserve(k.size() + 1u + part.size());
                    entry.append(k);
                    entry.push_back('=');
                    entry.append(part);
                    vc_entries.push_back(std::move(entry));
                }
            }

            std::vector<MetaBlock> blocks;
            if (!vc_entries.empty()) {
                std::vector<uint8_t> vc;
                const char *vendor = "takc";
                push_le32(vc, 4u);
                vc.insert(vc.end(), vendor, vendor + 4);
                push_le32(vc, static_cast<uint32_t>(vc_entries.size()));
                for (const auto &entry : vc_entries) {
                    push_le32(vc, static_cast<uint32_t>(entry.size()));
                    vc.insert(vc.end(), entry.begin(), entry.end());
                }
                if (vc.size() > kMaxFlacMetaBlockBytes) {
                    throw std::runtime_error("FLAC VORBIS_COMMENT block exceeds 16 MiB metadata limit");
                }
                blocks.push_back({4u, std::move(vc)});
            }
            if (!cuesheet_block.empty()) {
                if (cuesheet_block.size() > kMaxFlacMetaBlockBytes) {
                    throw std::runtime_error("FLAC CUESHEET block exceeds 16 MiB metadata limit");
                }
                blocks.push_back({5u, std::move(cuesheet_block)});
            }
            for (auto &pic : picture_blocks) {
                if (pic.size() > kMaxFlacMetaBlockBytes) {
                    throw std::runtime_error("FLAC PICTURE block exceeds 16 MiB metadata limit");
                }
                blocks.push_back({6u, std::move(pic)});
            }

            std::vector<uint8_t> out;
            for (size_t bi = 0u; bi < blocks.size(); ++bi) {
                bool const is_last = (bi + 1u == blocks.size());
                out.push_back(static_cast<uint8_t>((is_last ? 0x80u : 0x00u) | (blocks[bi].type & 0x7Fu)));
                push_be24(out, static_cast<uint32_t>(blocks[bi].payload.size()));
                out.insert(out.end(), blocks[bi].payload.begin(), blocks[bi].payload.end());
            }
            return out;
        }

    } // namespace

    void copy_flac_with_tags(std::istream &is, std::ostream &os, const std::map<std::string, std::string> &tags) {
        uint8_t head[8]{};
        is.read(reinterpret_cast<char *>(head), 8);
        if (!is || std::memcmp(head, "fLaC", 4) != 0 || (head[4] & 0x7Fu) != 0u || rd_be24(head + 5u) != 34u) {
            throw std::runtime_error("no .flac file");
        }
        std::vector<char> stream_info(34u);
        is.read(stream_info.data(), 34);
        for (bool last = (head[4] & 0x80u) != 0u; !last && is;) {
            uint8_t block[4]{};
            is.read(reinterpret_cast<char *>(block), 4);
            last = (block[0] & 0x80u) != 0u;
            is.seekg(static_cast<std::streamoff>(rd_be24(block + 1u)), std::ios::cur);
        }
        if (!is) throw std::runtime_error("the .flac file ends early");

        std::vector<uint8_t> const blocks = flac_tag_blocks(tags);
        head[4] = blocks.empty() ? 0x80u : 0x00u;
        os.write(reinterpret_cast<const char *>(head), 8);
        os.write(stream_info.data(), 34);
        os.write(reinterpret_cast<const char *>(blocks.data()), static_cast<std::streamsize>(blocks.size()));
        std::vector<char> buf(1u << 20);
        while (is && os) {
            is.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            os.write(buf.data(), is.gcount());
        }
        if (!is.eof() || !os) throw std::runtime_error("cannot copy the audio of the .flac file");
    }

    void write_flac_stream(std::ostream &os, const DecodedAudio &src_a, int preset,
                           const std::map<std::string, std::string> &tags, const std::atomic<bool> *cancel,
                           const std::function<void(double)> &progress) {
        if (src_a.channels == 0u || src_a.channels > 8u || src_a.sample_rate == 0u || src_a.sample_rate > 655350u) {
            throw std::runtime_error("FLAC supports 1..8 channels and sample rates up to 655350 Hz");
        }
        DecodedAudio a_holder;
        const DecodedAudio *ap = &src_a;
        if (src_a.kind == PcmKind::Float32 || src_a.kind == PcmKind::Float64) {
            a_holder = src_a;
            convert_pcm_bits_in_place(a_holder, 24);
            ap = &a_holder;
        }
        const DecodedAudio &a = *ap;
        uint16_t const bps = pcm_kind_bits(a.kind);
        uint16_t const sb = bps / 8u;

        // Precompute STREAMINFO 128-bit MD5 over signed LE PCM bytes so even piped stdout gets valid MD5.
        takx::Md5 md5;
        if (bps == 8u) {
            std::vector<uint8_t> s8(a.wav_pcm.size());
            for (size_t i = 0; i < s8.size(); ++i) s8[i] = static_cast<uint8_t>(a.wav_pcm[i] ^ 0x80u);
            if (!s8.empty()) md5.update(s8.data(), s8.size());
        } else if (!a.wav_pcm.empty()) {
            md5.update(a.wav_pcm.data(), a.wav_pcm.size());
        }
        md5.finalize();
        auto const md5_dig = md5.digest();

        constexpr uint32_t kBlockSize = 4096u;
        uint16_t const min_bs = (a.num_frames > 0ULL && a.num_frames < kBlockSize) ? static_cast<uint16_t>(a.num_frames)
                                                                                   : static_cast<uint16_t>(kBlockSize);
        uint16_t const max_bs = static_cast<uint16_t>(kBlockSize);

        std::vector<uint8_t> hdr;
        hdr.reserve(512u);
        hdr.insert(hdr.end(), {'f', 'L', 'a', 'C'});

        // Metadata Block 0: STREAMINFO (34 bytes)
        std::vector<uint8_t> const tag_blocks = flac_tag_blocks(tags);
        hdr.push_back(tag_blocks.empty() ? 0x80u : 0x00u);
        push_be24(hdr, 34u);
        push_be16(hdr, min_bs);
        push_be16(hdr, max_bs);
        push_be24(hdr, 0u);
        push_be24(hdr, 0u);
        uint64_t const si_x = (static_cast<uint64_t>(a.sample_rate & 0xFFFFFu) << 44) |
                              (static_cast<uint64_t>((a.channels - 1u) & 0x7u) << 41) |
                              (static_cast<uint64_t>((bps - 1u) & 0x1Fu) << 36) | (a.num_frames & 0xFFFFFFFFFULL);
        push_be64(hdr, si_x);
        hdr.insert(hdr.end(), md5_dig.begin(), md5_dig.end());
        hdr.insert(hdr.end(), tag_blocks.begin(), tag_blocks.end());
        os.write(reinterpret_cast<const char *>(hdr.data()), static_cast<std::streamsize>(hdr.size()));

        uint8_t sr_code = 0u;
        if (a.sample_rate == 88200u)
            sr_code = 1u;
        else if (a.sample_rate == 176400u)
            sr_code = 2u;
        else if (a.sample_rate == 192000u)
            sr_code = 3u;
        else if (a.sample_rate == 8000u)
            sr_code = 4u;
        else if (a.sample_rate == 16000u)
            sr_code = 5u;
        else if (a.sample_rate == 22050u)
            sr_code = 6u;
        else if (a.sample_rate == 24000u)
            sr_code = 7u;
        else if (a.sample_rate == 32000u)
            sr_code = 8u;
        else if (a.sample_rate == 44100u)
            sr_code = 9u;
        else if (a.sample_rate == 48000u)
            sr_code = 10u;
        else if (a.sample_rate == 96000u)
            sr_code = 11u;

        uint8_t bps_code = 0u;
        if (bps == 8u)
            bps_code = 1u;
        else if (bps == 16u)
            bps_code = 4u;
        else if (bps == 24u)
            bps_code = 6u;
        // For 32-bit, bps_code = 0 (use STREAMINFO) maximizes compatibility across FLAC decoders.

        std::vector<std::vector<int64_t>> ch_s(a.channels);
        uint64_t pos = 0ULL;
        uint64_t frame_num = 0ULL;
        while (pos < a.num_frames || (a.num_frames == 0ULL && frame_num == 0ULL)) {
            uint32_t const n = static_cast<uint32_t>(std::min<uint64_t>(kBlockSize, a.num_frames - pos));
            if (n == 0u) break;
            throw_if_cancelled(cancel);
            if (progress) progress(static_cast<double>(pos) / static_cast<double>(a.num_frames));
            for (uint16_t c = 0; c < a.channels; ++c) {
                ch_s[c].resize(n);
                for (uint32_t i = 0; i < n; ++i) {
                    size_t const idx = (static_cast<size_t>(pos + i) * a.channels + c) * sb;
                    const uint8_t *p = a.wav_pcm.data() + idx;
                    if (bps == 8u)
                        ch_s[c][i] = static_cast<int64_t>(p[0]) - 128LL;
                    else if (bps == 16u)
                        ch_s[c][i] = static_cast<int16_t>(rd_le16(p));
                    else if (bps == 24u)
                        ch_s[c][i] = sign_extend24(rd_le24(p));
                    else
                        ch_s[c][i] = static_cast<int32_t>(rd_le32(p));
                }
            }

            uint8_t ch_assign = static_cast<uint8_t>(a.channels - 1u);
            std::vector<FlacBitWriter> best_subs(a.channels);
            if (a.channels == 2u) {
                FlacBitWriter sub_l = flac_encode_best_subframe(ch_s[0], bps, preset);
                FlacBitWriter sub_r = flac_encode_best_subframe(ch_s[1], bps, preset);
                size_t best_bits = sub_l.bit_size() + sub_r.bit_size();
                ch_assign = 1u;

                std::vector<int64_t> mid(n), side(n);
                for (uint32_t i = 0; i < n; ++i) {
                    side[i] = ch_s[0][i] - ch_s[1][i];
                    mid[i] = (ch_s[0][i] + ch_s[1][i]) >> 1;
                }
                FlacBitWriter sub_s = flac_encode_best_subframe(side, bps + 1, preset);
                FlacBitWriter sub_m = flac_encode_best_subframe(mid, bps, preset);

                size_t const ms_bits = sub_m.bit_size() + sub_s.bit_size();
                size_t const ls_bits = sub_l.bit_size() + sub_s.bit_size();
                size_t const sr_bits = sub_s.bit_size() + sub_r.bit_size();

                best_subs[0] = std::move(sub_l);
                best_subs[1] = std::move(sub_r);
                if (ms_bits < best_bits && ms_bits <= ls_bits && ms_bits <= sr_bits) {
                    ch_assign = 10u;
                    best_subs[0] = std::move(sub_m);
                    best_subs[1] = std::move(sub_s);
                } else if (ls_bits < best_bits && ls_bits <= sr_bits) {
                    ch_assign = 8u;
                    best_subs[1] = std::move(sub_s);
                } else if (sr_bits < best_bits) {
                    ch_assign = 9u;
                    best_subs[0] = std::move(sub_s);
                }
            } else {
                for (uint16_t c = 0; c < a.channels; ++c) {
                    best_subs[c] = flac_encode_best_subframe(ch_s[c], bps, preset);
                }
            }

            uint8_t const bs_code = (n == 4096u) ? 12u : 7u;
            FlacBitWriter fbw;
            fbw.reserve(n * a.channels * sb + 64u);
            fbw.write_uint(0xFFF8ULL, 16); // sync + fixed blocking strategy (0)
            fbw.write_uint(bs_code, 4);
            fbw.write_uint(sr_code, 4);
            fbw.write_uint(ch_assign, 4);
            fbw.write_uint(bps_code, 3);
            fbw.write_uint(0ULL, 1);
            fbw.write_utf8_uint(frame_num);
            if (bs_code == 7u) fbw.write_uint(n - 1u, 16);
            uint8_t const crc8 = flac_crc8(fbw.bytes().data(), fbw.bytes().size());
            fbw.write_uint(crc8, 8);

            // Concatenate bit-packed subframes
            for (uint16_t c = 0; c < a.channels; ++c) {
                const auto &sb_bytes = best_subs[c].bytes();
                size_t const total_b = best_subs[c].bit_size();
                size_t const full_bytes = sb_bytes.size();
                for (size_t bi = 0; bi < full_bytes; ++bi) fbw.write_uint(sb_bytes[bi], 8);
                size_t const rem_b = total_b - full_bytes * 8u;
                if (rem_b > 0u) {
                    // Extract unwritten tail bits via copy + align
                    FlacBitWriter tail = best_subs[c];
                    tail.align_zero();
                    uint8_t const last_byte = tail.bytes().back();
                    fbw.write_uint(static_cast<uint64_t>(last_byte >> (8u - rem_b)), static_cast<int>(rem_b));
                }
            }
            fbw.align_zero();
            uint16_t const crc16 = flac_crc16(fbw.bytes().data(), fbw.bytes().size());
            fbw.write_uint(crc16, 16);

            os.write(reinterpret_cast<const char *>(fbw.bytes().data()),
                     static_cast<std::streamsize>(fbw.bytes().size()));
            pos += n;
            ++frame_num;
        }
        if (!os) throw std::runtime_error("Failed writing FLAC stream");
    }

} // namespace takio::detail
