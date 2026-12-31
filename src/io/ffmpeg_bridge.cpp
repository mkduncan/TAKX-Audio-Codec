// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "audio_transcoder_internal.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifdef _MSC_VER
#include <Windows.h>
#else
#include <windows.h>
#endif
#include <fcntl.h>
#include <io.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace takio::detail {

    // =====================================================================
    // File / Stream Helpers & Safe Subprocess FFmpeg / FFprobe Bridge
    // =====================================================================
    std::vector<uint8_t> slurp_file_or_stdin(const std::string &path) {
        std::vector<uint8_t> buf;
        if (path == "-") {
#ifdef _WIN32
            (void)_setmode(_fileno(stdin), _O_BINARY);
#endif
            char chunk[65536];
            while (std::cin.read(chunk, sizeof(chunk)) || std::cin.gcount() > 0) {
                auto const n = static_cast<size_t>(std::cin.gcount());
                buf.insert(buf.end(), reinterpret_cast<const uint8_t *>(chunk),
                           reinterpret_cast<const uint8_t *>(chunk) + n);
                if (!std::cin) break;
            }
            return buf;
        }
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (!ifs) throw std::runtime_error("Cannot open input audio file: " + path);
        auto const end_pos = ifs.tellg();
        if (end_pos > 0) {
            buf.resize(static_cast<size_t>(end_pos));
            ifs.seekg(0, std::ios::beg);
            ifs.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(buf.size()));
            buf.resize(static_cast<size_t>(ifs.gcount()));
        }
        return buf;
    }

    void stream_file_to_stdout(const std::string &path) {
#ifdef _WIN32
        (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) throw std::runtime_error("Cannot open temporary output file for stdout streaming");
        char chunk[65536];
        while (ifs.read(chunk, sizeof(chunk)) || ifs.gcount() > 0) {
            std::cout.write(chunk, ifs.gcount());
            if (!std::cout) throw std::runtime_error("Failed writing encoded audio to stdout");
            if (!ifs) break;
        }
        std::cout.flush();
    }

    std::vector<std::string> split_multivalue_tag_parts(const std::string &value) {
        std::vector<std::string> parts;
        size_t start = 0u;
        while (start <= value.size()) {
            size_t const nul = value.find('\0', start);
            std::string part = (nul == std::string::npos) ? value.substr(start) : value.substr(start, nul - start);
            if (!part.empty()) parts.push_back(std::move(part));
            if (nul == std::string::npos) break;
            start = nul + 1u;
        }
        return parts;
    }

    std::string sanitize_ffmpeg_metadata_value(const std::string &value) {
        auto const parts = split_multivalue_tag_parts(value);
        if (parts.empty()) return {};
        if (parts.size() == 1u) return parts[0];
        std::string out = parts[0];
        for (size_t i = 1u; i < parts.size(); ++i) {
            out.append("; ");
            out.append(parts[i]);
        }
        return out;
    }

    namespace {
        constexpr uint32_t kMaxSynchsafeSize = 0x10000000u;

        bool decode_synchsafe_u32(const uint8_t p[4], uint32_t &out) noexcept {
            if (((p[0] | p[1] | p[2] | p[3]) & 0x80u) != 0u) return false;
            out = (static_cast<uint32_t>(p[0]) << 21) | (static_cast<uint32_t>(p[1]) << 14) |
                  (static_cast<uint32_t>(p[2]) << 7) | static_cast<uint32_t>(p[3]);
            return true;
        }

        void encode_synchsafe_u32(uint32_t v, uint8_t out[4]) noexcept {
            out[0] = static_cast<uint8_t>((v >> 21) & 0x7Fu);
            out[1] = static_cast<uint8_t>((v >> 14) & 0x7Fu);
            out[2] = static_cast<uint8_t>((v >> 7) & 0x7Fu);
            out[3] = static_cast<uint8_t>(v & 0x7Fu);
        }

        std::string strip_nul_bytes(const std::string &s) {
            std::string out;
            out.reserve(s.size());
            for (char const ch : s) {
                if (ch != '\0') out.push_back(ch);
            }
            return out;
        }

        void append_joined_nul(std::vector<uint8_t> &dst, const std::vector<std::string> &parts) {
            for (size_t i = 0u; i < parts.size(); ++i) {
                if (i > 0u) dst.push_back(0u);
                const auto &p = parts[i];
                dst.insert(dst.end(), reinterpret_cast<const uint8_t *>(p.data()),
                           reinterpret_cast<const uint8_t *>(p.data()) + p.size());
            }
        }

        bool find_mp4_child_box(const std::vector<uint8_t> &buf, size_t start, size_t end, const char fourcc[4],
                                size_t &out_off, uint32_t &out_sz) noexcept {
            size_t pos = start;
            while (pos + 8u <= end) {
                uint32_t const sz = rd_be32(buf.data() + pos);
                if (sz < 8u || static_cast<size_t>(sz) > end - pos) return false;
                if (std::memcmp(buf.data() + pos + 4u, fourcc, 4u) == 0) {
                    out_off = pos;
                    out_sz = sz;
                    return true;
                }
                pos += static_cast<size_t>(sz);
            }
            return false;
        }

        std::string id3v24_frame_id_for_key(const std::string &lower_key) {
            if (lower_key == "artist") return "TPE1";
            if (lower_key == "album_artist" || lower_key == "albumartist") return "TPE2";
            if (lower_key == "title") return "TIT2";
            if (lower_key == "album") return "TALB";
            if (lower_key == "genre") return "TCON";
            if (lower_key == "composer") return "TCOM";
            if (lower_key == "publisher") return "TPUB";
            if (lower_key == "grouping") return "TIT1";
            if (lower_key == "date" || lower_key == "year") return "TDRC";
            return {};
        }

        std::string mp4_ilst_fourcc_for_key(const std::string &lower_key) {
            if (lower_key == "artist")
                return "\xA9"
                       "ART";
            if (lower_key == "album_artist" || lower_key == "albumartist") return "aART";
            if (lower_key == "title")
                return "\xA9"
                       "nam";
            if (lower_key == "album")
                return "\xA9"
                       "alb";
            if (lower_key == "genre")
                return "\xA9"
                       "gen";
            if (lower_key == "composer")
                return "\xA9"
                       "wrt";
            if (lower_key == "comment")
                return "\xA9"
                       "cmt";
            if (lower_key == "grouping")
                return "\xA9"
                       "grp";
            if (lower_key == "date" || lower_key == "year")
                return "\xA9"
                       "day";
            return {};
        }

        struct EmbeddedPicture {
            std::vector<uint8_t> block;
            FlacPicture picture; // points into `block`
        };

        // `stored` counts every picture in the tags, including those that cannot be read.
        std::vector<EmbeddedPicture> read_embedded_pictures(const std::map<std::string, std::string> &tags,
                                                            size_t &stored) {
            std::vector<EmbeddedPicture> pictures;
            for (const auto &[k, v] : tags) {
                if (to_lower_ascii(strip_nul_bytes(k)) != "metadata_block_picture") continue;
                for (const auto &part : split_multivalue_tag_parts(v)) {
                    ++stored;
                    EmbeddedPicture p;
                    if (base64_decode(part, p.block) && parse_flac_picture_block(p.block, p.picture)) {
                        pictures.push_back(std::move(p));
                    }
                }
            }
            return pictures;
        }

        // The type is taken from the picture itself: taggers often declare the wrong one.
        bool is_jpeg(std::span<const uint8_t> data) noexcept {
            return data.size() >= 3u && std::memcmp(data.data(), "\xFF\xD8\xFF", 3u) == 0;
        }
        bool is_png(std::span<const uint8_t> data) noexcept {
            return data.size() >= 8u && std::memcmp(data.data(), "\x89PNG\r\n\x1A\n", 8u) == 0;
        }

        void append_apic_frames(std::vector<uint8_t> &body, const std::vector<EmbeddedPicture> &pictures) {
            // ID3v2.4 allows each description once. The first picture with a description keeps it; the others get
            // a number that no picture has.
            std::map<std::string, bool> used;
            for (const auto &p : pictures) used.emplace(strip_nul_bytes(std::string(p.picture.description)), false);
            for (const auto &p : pictures) {
                std::string const mime = is_jpeg(p.picture.data)  ? "image/jpeg"
                                         : is_png(p.picture.data) ? "image/png"
                                                                  : strip_nul_bytes(std::string(p.picture.mime_type));
                std::string desc = strip_nul_bytes(std::string(p.picture.description));
                if (used[desc]) {
                    std::string const base = desc.empty() ? "(" : desc + " (";
                    for (size_t n = 2u; used.contains(desc); ++n) desc = base + std::to_string(n) + ")";
                }
                used[desc] = true;
                size_t const frame_size = 1u + mime.size() + 1u + 1u + desc.size() + 1u + p.picture.data.size();
                uint8_t size_enc[4]{};
                encode_synchsafe_u32(static_cast<uint32_t>(frame_size), size_enc);
                body.insert(body.end(), {'A', 'P', 'I', 'C'});
                body.insert(body.end(), size_enc, size_enc + 4u);
                body.insert(body.end(), {0u, 0u, 0x03u}); // no flags, UTF-8
                body.insert(body.end(), mime.begin(), mime.end());
                body.push_back(0u);
                body.push_back(static_cast<uint8_t>(p.picture.type <= 20u ? p.picture.type : 0u));
                body.insert(body.end(), desc.begin(), desc.end());
                body.push_back(0u);
                body.insert(body.end(), p.picture.data.begin(), p.picture.data.end());
            }
        }

        // `id3` holds the complete ID3v2.4 tag and nothing after it.
        bool patch_id3v24_tag(std::vector<uint8_t> &id3, const std::map<std::string, std::string> &tags,
                              const std::vector<EmbeddedPicture> &pictures) {
            std::map<std::string, std::vector<std::string>> std_frames;
            std::map<std::string, std::vector<std::string>> custom_frames;
            bool has_lyrics = false;
            for (const auto &[k, v] : tags) {
                std::string const lk = to_lower_ascii(strip_nul_bytes(k));
                if (lk.empty() || is_binary_block_tag(lk)) continue;
                has_lyrics = has_lyrics || lk == "lyrics";
                auto parts = split_multivalue_tag_parts(v);
                if (parts.size() < 2u) continue;
                std::string const fid = id3v24_frame_id_for_key(lk);
                if (!fid.empty()) {
                    std_frames.try_emplace(fid, std::move(parts));
                } else {
                    custom_frames.try_emplace(lk, std::move(parts));
                }
            }
            if (std_frames.empty() && custom_frames.empty() && pictures.empty() && !has_lyrics) return false;

            size_t const tag_end = id3.size();
            std::vector<uint8_t> body;
            body.reserve(tag_end + 64u);
            bool modified = false;
            size_t pos = 10u;
            while (pos < tag_end) {
                if (id3[pos] == 0u) break; // padding
                if (tag_end - pos < 10u) return false;
                std::string const fid(reinterpret_cast<const char *>(id3.data() + pos), 4u);
                std::string new_fid = fid;
                uint32_t frame_sz = 0u;
                if (!decode_synchsafe_u32(id3.data() + pos + 4u, frame_sz)) return false;
                if (static_cast<size_t>(frame_sz) > tag_end - pos - 10u) return false;

                uint8_t const flags0 = id3[pos + 8u];
                uint8_t const flags1 = id3[pos + 9u];
                const uint8_t *payload = id3.data() + pos + 10u;
                bool replaced = false;
                std::vector<uint8_t> new_payload;

                if ((flags1 & 0x03u) == 0u && frame_sz >= 1u && payload[0] == 0x03u) {
                    auto const sit = std_frames.find(fid);
                    if (sit != std_frames.end()) {
                        new_payload.push_back(0x03u);
                        append_joined_nul(new_payload, sit->second);
                        replaced = true;
                    } else if (fid == "TXXX" && frame_sz >= 2u) {
                        const uint8_t *p_begin = payload + 1u;
                        const uint8_t *p_end = payload + frame_sz;
                        const void *nul_ptr = std::memchr(p_begin, 0, static_cast<size_t>(p_end - p_begin));
                        if (nul_ptr != nullptr) {
                            auto const *d_end = static_cast<const uint8_t *>(nul_ptr);
                            std::string const desc = to_lower_ascii(std::string(reinterpret_cast<const char *>(p_begin),
                                                                                static_cast<size_t>(d_end - p_begin)));
                            auto const cit = custom_frames.find(desc);
                            if (desc == "uslt" && has_lyrics) {
                                // FFmpeg puts lyrics into a field of its own instead of the frame for them.
                                new_fid = "USLT";
                                new_payload = {0x03u, 'X', 'X', 'X', 0u}; // UTF-8, language unknown, no title
                                new_payload.insert(new_payload.end(), d_end + 1, p_end);
                                replaced = true;
                            } else if (cit != custom_frames.end()) {
                                new_payload.push_back(0x03u);
                                new_payload.insert(new_payload.end(), p_begin, d_end);
                                new_payload.push_back(0u);
                                append_joined_nul(new_payload, cit->second);
                                replaced = true;
                            }
                        }
                    }
                }

                if (replaced && new_payload.size() < kMaxSynchsafeSize) {
                    uint8_t fsz_enc[4]{};
                    encode_synchsafe_u32(static_cast<uint32_t>(new_payload.size()), fsz_enc);
                    body.insert(body.end(), new_fid.begin(), new_fid.end());
                    body.insert(body.end(), fsz_enc, fsz_enc + 4u);
                    body.push_back(flags0);
                    body.push_back(flags1);
                    body.insert(body.end(), new_payload.begin(), new_payload.end());
                    modified = true;
                } else {
                    size_t const total_frame = 10u + static_cast<size_t>(frame_sz);
                    body.insert(body.end(), id3.begin() + static_cast<std::ptrdiff_t>(pos),
                                id3.begin() + static_cast<std::ptrdiff_t>(pos + total_frame));
                }
                pos += 10u + static_cast<size_t>(frame_sz);
            }

            append_apic_frames(body, pictures);
            body.insert(body.end(), id3.begin() + static_cast<std::ptrdiff_t>(pos), id3.end());

            if ((!modified && pictures.empty()) || body.size() >= kMaxSynchsafeSize) return false;
            id3.resize(10u);
            encode_synchsafe_u32(static_cast<uint32_t>(body.size()), id3.data() + 6u);
            id3.insert(id3.end(), body.begin(), body.end());
            return true;
        }

        // `moov` holds the complete movie box and nothing after it.
        bool patch_moov_tags(std::vector<uint8_t> &moov, const std::map<std::string, std::string> &tags,
                             const std::vector<EmbeddedPicture> &covers) {
            std::map<std::string, std::vector<std::string>> ilst_map;
            for (const auto &[k, v] : tags) {
                std::string const lk = to_lower_ascii(strip_nul_bytes(k));
                if (lk.empty() || is_binary_block_tag(lk)) continue;
                auto parts = split_multivalue_tag_parts(v);
                if (parts.size() < 2u) continue;
                std::string const fourcc = mp4_ilst_fourcc_for_key(lk);
                if (!fourcc.empty()) ilst_map.try_emplace(fourcc, std::move(parts));
            }
            if (ilst_map.empty() && covers.empty()) return false;

            uint32_t const moov_sz = rd_be32(moov.data());
            size_t udta_off = 0u;
            uint32_t udta_sz = 0u;
            if (!find_mp4_child_box(moov, 8u, moov.size(), "udta", udta_off, udta_sz)) return false;

            size_t meta_off = 0u;
            uint32_t meta_sz = 0u;
            if (!find_mp4_child_box(moov, udta_off + 8u, udta_off + static_cast<size_t>(udta_sz), "meta", meta_off,
                                    meta_sz))
                return false;
            if (meta_sz < 12u) return false;

            size_t ilst_off = 0u;
            uint32_t ilst_sz = 0u;
            if (!find_mp4_child_box(moov, meta_off + 12u, meta_off + static_cast<size_t>(meta_sz), "ilst", ilst_off,
                                    ilst_sz)) {
                return false;
            }

            std::vector<uint8_t> new_ilst_body;
            new_ilst_body.reserve(static_cast<size_t>(ilst_sz) + 64u);
            size_t const ilst_end = ilst_off + static_cast<size_t>(ilst_sz);
            size_t ipos = ilst_off + 8u;
            bool modified = false;
            while (ipos < ilst_end) {
                if (ilst_end - ipos < 8u) return false;
                uint32_t const item_sz = rd_be32(moov.data() + ipos);
                if (item_sz < 8u || static_cast<size_t>(item_sz) > ilst_end - ipos) return false;
                std::string const fcc(reinterpret_cast<const char *>(moov.data() + ipos + 4u), 4u);
                auto const it = ilst_map.find(fcc);
                if (it != ilst_map.end()) {
                    std::vector<uint8_t> item_payload;
                    for (const auto &part : it->second) {
                        if (part.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max()) - 16u) return false;
                        uint32_t const data_sz = static_cast<uint32_t>(16u + part.size());
                        if (item_payload.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max()) - data_sz) {
                            return false;
                        }
                        push_be32(item_payload, data_sz);
                        item_payload.insert(item_payload.end(), {'d', 'a', 't', 'a'});
                        push_be32(item_payload, 1u); // UTF-8 text
                        push_be32(item_payload, 0u); // default locale
                        item_payload.insert(item_payload.end(), reinterpret_cast<const uint8_t *>(part.data()),
                                            reinterpret_cast<const uint8_t *>(part.data()) + part.size());
                    }
                    if (item_payload.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max()) - 8u)
                        return false;
                    push_be32(new_ilst_body, static_cast<uint32_t>(8u + item_payload.size()));
                    new_ilst_body.insert(new_ilst_body.end(), reinterpret_cast<const uint8_t *>(fcc.data()),
                                         reinterpret_cast<const uint8_t *>(fcc.data()) + 4u);
                    new_ilst_body.insert(new_ilst_body.end(), item_payload.begin(), item_payload.end());
                    modified = true;
                } else {
                    new_ilst_body.insert(new_ilst_body.end(), moov.begin() + static_cast<std::ptrdiff_t>(ipos),
                                         moov.begin() + static_cast<std::ptrdiff_t>(ipos + item_sz));
                }
                ipos += static_cast<size_t>(item_sz);
            }
            if (ipos != ilst_end || (!modified && covers.empty())) return false;

            constexpr uint64_t kMaxBox = std::numeric_limits<uint32_t>::max();
            if (!covers.empty()) {
                std::vector<uint8_t> covr;
                for (const auto &p : covers) {
                    push_be32(covr, static_cast<uint32_t>(16u + p.picture.data.size()));
                    covr.insert(covr.end(), {'d', 'a', 't', 'a'});
                    push_be32(covr, is_jpeg(p.picture.data) ? 13u : 14u); // JPEG or PNG
                    push_be32(covr, 0u);                                  // default locale
                    covr.insert(covr.end(), p.picture.data.begin(), p.picture.data.end());
                }
                if (covr.size() > static_cast<size_t>(kMaxBox) - 8u) return false;
                push_be32(new_ilst_body, static_cast<uint32_t>(8u + covr.size()));
                new_ilst_body.insert(new_ilst_body.end(), {'c', 'o', 'v', 'r'});
                new_ilst_body.insert(new_ilst_body.end(), covr.begin(), covr.end());
            }
            if (new_ilst_body.size() > static_cast<size_t>(kMaxBox) - 8u) return false;
            uint64_t const new_ilst_sz = 8ULL + static_cast<uint64_t>(new_ilst_body.size());
            int64_t const delta = static_cast<int64_t>(new_ilst_sz) - static_cast<int64_t>(ilst_sz);
            int64_t const new_meta_sz = static_cast<int64_t>(meta_sz) + delta;
            int64_t const new_udta_sz = static_cast<int64_t>(udta_sz) + delta;
            int64_t const new_moov_sz = static_cast<int64_t>(moov_sz) + delta;
            if (new_meta_sz < 12 || new_meta_sz > static_cast<int64_t>(kMaxBox) || new_udta_sz < 8 ||
                new_udta_sz > static_cast<int64_t>(kMaxBox) || new_moov_sz < 8 ||
                new_moov_sz > static_cast<int64_t>(kMaxBox)) {
                return false;
            }

            std::vector<uint8_t> rebuilt;
            rebuilt.reserve(static_cast<size_t>(new_moov_sz));
            rebuilt.insert(rebuilt.end(), moov.begin(), moov.begin() + static_cast<std::ptrdiff_t>(ilst_off));
            push_be32(rebuilt, static_cast<uint32_t>(new_ilst_sz));
            rebuilt.insert(rebuilt.end(), {'i', 'l', 's', 't'});
            rebuilt.insert(rebuilt.end(), new_ilst_body.begin(), new_ilst_body.end());
            rebuilt.insert(rebuilt.end(), moov.begin() + static_cast<std::ptrdiff_t>(ilst_end), moov.end());

            wr_be32(rebuilt.data(), static_cast<uint32_t>(new_moov_sz));
            wr_be32(rebuilt.data() + udta_off, static_cast<uint32_t>(new_udta_sz));
            wr_be32(rebuilt.data() + meta_off, static_cast<uint32_t>(new_meta_sz));
            moov = std::move(rebuilt);
            return true;
        }

        // Both writers below touch only the metadata. The audio can be gigabytes and never enters memory.
        bool patch_mp3_file(const std::string &path, const std::map<std::string, std::string> &tags,
                            const std::vector<EmbeddedPicture> &pictures) {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            if (!in) throw std::runtime_error("Cannot reopen '" + path + "' to write its tags");
            auto const file_size = static_cast<uint64_t>(in.tellg());
            uint8_t hdr[10]{};
            in.seekg(0);
            if (!in.read(reinterpret_cast<char *>(hdr), sizeof(hdr))) return false;
            // Require a clean ID3v2.4 header without unsynchronisation, extended header, or footer flags.
            uint32_t tag_size = 0u;
            if (std::memcmp(hdr, "ID3\x04\0\0", 6u) != 0 || !decode_synchsafe_u32(hdr + 6u, tag_size)) return false;
            if (tag_size > file_size - sizeof(hdr)) return false;
            std::vector<uint8_t> id3(sizeof(hdr) + static_cast<size_t>(tag_size));
            in.seekg(0);
            if (!in.read(reinterpret_cast<char *>(id3.data()), static_cast<std::streamsize>(id3.size()))) return false;
            if (!patch_id3v24_tag(id3, tags, pictures)) return false;

            TempWavGuard tmp;
            tmp.path = path + ".tags";
            std::ofstream out(tmp.path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(id3.data()), static_cast<std::streamsize>(id3.size()));
            char chunk[65536];
            do {
                in.read(chunk, sizeof(chunk));
                out.write(chunk, in.gcount());
            } while (in && out);
            out.close();
            if (!out || !in.eof()) throw std::runtime_error("Failed writing the tags of '" + path + "'");
            in.close();
            std::error_code ec;
            std::filesystem::rename(tmp.path, path, ec);
            if (ec) throw std::runtime_error("Failed writing the tags of '" + path + "': " + ec.message());
            tmp.path.clear();
            return true;
        }

        bool patch_mp4_file(const std::string &path, const std::map<std::string, std::string> &tags,
                            const std::vector<EmbeddedPicture> &covers) {
            std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out | std::ios::ate);
            if (!file) throw std::runtime_error("Cannot reopen '" + path + "' to write its tags");
            auto const file_size = static_cast<uint64_t>(file.tellg());
            bool found_mdat = false;
            uint64_t pos = 0u;
            while (file_size - pos >= 8u) {
                uint8_t hdr[16]{};
                file.seekg(static_cast<std::streamoff>(pos));
                if (!file.read(reinterpret_cast<char *>(hdr), 8)) return false;
                uint64_t box_size = rd_be32(hdr);
                uint64_t header_size = 8u;
                if (box_size == 1u) { // 64-bit size, used for more than 4 GiB of audio
                    if (!file.read(reinterpret_cast<char *>(hdr + 8), 8)) return false;
                    box_size = rd_be64(hdr + 8);
                    header_size = 16u;
                }
                if (box_size < header_size || box_size > file_size - pos) return false;
                if (std::memcmp(hdr + 4, "mdat", 4u) == 0) {
                    found_mdat = true;
                } else if (std::memcmp(hdr + 4, "moov", 4u) == 0) {
                    // After the audio, so that chunk offsets stay valid; last, so that it can change size in place.
                    if (!found_mdat || header_size != 8u || pos + box_size != file_size) return false;
                    std::vector<uint8_t> moov(static_cast<size_t>(box_size));
                    file.seekg(static_cast<std::streamoff>(pos));
                    if (!file.read(reinterpret_cast<char *>(moov.data()), static_cast<std::streamsize>(moov.size()))) {
                        return false;
                    }
                    if (!patch_moov_tags(moov, tags, covers)) return false;
                    file.seekp(static_cast<std::streamoff>(pos));
                    file.write(reinterpret_cast<const char *>(moov.data()), static_cast<std::streamsize>(moov.size()));
                    file.close();
                    if (!file) throw std::runtime_error("Failed writing the tags of '" + path + "'");
                    std::filesystem::resize_file(path, pos + moov.size());
                    return true;
                }
                pos += box_size;
            }
            return false;
        }
    } // namespace

    // Tags of a .takx file have the names of FLAC files. Players find them in another format only by the names that
    // this has, which FFmpeg writes for its own names.
    static std::map<std::string, std::string> names_for_ffmpeg(const std::map<std::string, std::string> &tags,
                                                               AudioFormat fmt) {
        if (fmt != AudioFormat::Unknown) return tags;                               // as before: the names as they are
        bool const is_ape = fmt == AudioFormat::WavPack || fmt == AudioFormat::Tta; // written as they are given
        std::map<std::string, std::string> out;
        std::map<std::string, std::string> parts; // of "3/12"
        for (const auto &[key, value] : tags) {
            std::string const lower = to_lower_ascii(key);
            std::string name = key;
            if (lower == "tracknumber" || lower == "tracktotal" || lower == "discnumber" || lower == "disctotal") {
                parts.try_emplace(lower, value);
                continue;
            }
            if (lower == "albumartist") name = is_ape ? "Album Artist" : "album_artist";
            if (lower == "organization") name = is_ape ? "Publisher" : "publisher";
            if (lower == "encodedby" && !is_ape) name = "encoded_by";
            if (lower == "lyrics" && !is_ape) name = "lyrics";
            if (lower == "date" && is_ape) name = "Year";
            out.try_emplace(name, value);
        }
        for (bool const is_track : {true, false}) {
            std::string const number = parts[is_track ? "tracknumber" : "discnumber"];
            std::string const total = parts[is_track ? "tracktotal" : "disctotal"];
            bool const joined = !number.empty() && !total.empty() &&
                                number.find_first_of(std::string_view("/\0", 2u)) == std::string::npos;
            if (!number.empty()) {
                std::string value = number;
                if (joined) value.append("/").append(total);
                out.try_emplace(is_track ? (is_ape ? "Track" : "track") : (is_ape ? "Disc" : "disc"), std::move(value));
            }
            if (!total.empty() && !joined) out.try_emplace(is_track ? "TRACKTOTAL" : "DISCTOTAL", total);
        }
        return out;
    }

    bool patch_tags_in_file(const std::string &path, AudioFormat fmt, const std::map<std::string, std::string> &tags,
                            size_t &pictures_left_out) {
        size_t stored = 0u;
        auto pictures = read_embedded_pictures(tags, stored);
        if (fmt != AudioFormat::Mp3) {
            std::erase_if(pictures,
                          [](const EmbeddedPicture &p) { return !is_jpeg(p.picture.data) && !is_png(p.picture.data); });
        }
        bool const changed =
            (fmt == AudioFormat::Mp3) ? patch_mp3_file(path, tags, pictures) : patch_mp4_file(path, tags, pictures);
        pictures_left_out = stored - (changed ? pictures.size() : 0u);
        return changed;
    }

    namespace {
        struct ProcResult {
            int exit_code = -1;
            bool spawn_failed = false;
            std::string output;
        };

#ifdef _WIN32
        struct WinHandleGuard {
            HANDLE h = nullptr;
            explicit WinHandleGuard(HANDLE handle) noexcept : h(handle) {}
            WinHandleGuard(const WinHandleGuard &) = delete;
            WinHandleGuard &operator=(const WinHandleGuard &) = delete;
            ~WinHandleGuard() noexcept {
                if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                    CloseHandle(h);
                    h = nullptr;
                }
            }
        };

        std::wstring widen_arg_utf8_or_acp(const std::string &s) {
            if (s.empty()) return std::wstring();
            int n =
                MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
            UINT cp = CP_UTF8;
            DWORD flags = MB_ERR_INVALID_CHARS;
            if (n <= 0) {
                cp = CP_ACP;
                flags = 0;
                n = MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), nullptr, 0);
            }
            if (n <= 0) return std::wstring(s.begin(), s.end());
            std::wstring w(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), w.data(), n);
            return w;
        }

        void append_win32_quoted_arg(std::wstring &cmd, const std::wstring &arg) {
            if (!cmd.empty()) cmd.push_back(L' ');
            if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
                cmd.append(arg);
                return;
            }
            cmd.push_back(L'"');
            for (size_t i = 0;; ++i) {
                size_t num_bs = 0u;
                while (i < arg.size() && arg[i] == L'\\') {
                    ++i;
                    ++num_bs;
                }
                if (i == arg.size()) {
                    cmd.append(num_bs * 2u, L'\\');
                    break;
                }
                if (arg[i] == L'"') {
                    cmd.append(num_bs * 2u + 1u, L'\\');
                    cmd.push_back(L'"');
                } else {
                    cmd.append(num_bs, L'\\');
                    cmd.push_back(arg[i]);
                }
            }
            cmd.push_back(L'"');
        }

        // Resolve bare executable names exclusively from PATH (excluding '.' / empty
        // entries) so CreateProcessW never searches CWD or the application directory.
        std::wstring resolve_exe_from_path_only(const std::wstring &exe_name) {
            if (exe_name.empty()) return {};
            if (exe_name.find(L'\\') != std::wstring::npos || exe_name.find(L'/') != std::wstring::npos ||
                exe_name.find(L':') != std::wstring::npos) {
                return exe_name;
            }
            DWORD const path_len = GetEnvironmentVariableW(L"PATH", nullptr, 0);
            if (path_len == 0) return {};
            std::wstring raw_path(static_cast<size_t>(path_len), L'\0');
            DWORD const got = GetEnvironmentVariableW(L"PATH", raw_path.data(), path_len);
            if (got == 0) return {};
            raw_path.resize(got);

            std::wstring sanitized_path;
            size_t start = 0;
            while (start <= raw_path.size()) {
                size_t const semi = raw_path.find(L';', start);
                std::wstring entry =
                    (semi == std::wstring::npos) ? raw_path.substr(start) : raw_path.substr(start, semi - start);
                while (!entry.empty() && (entry.front() == L' ' || entry.front() == L'"')) entry.erase(entry.begin());
                while (!entry.empty() && (entry.back() == L' ' || entry.back() == L'"')) entry.pop_back();
                if (!entry.empty() && entry != L"." && entry != L".\\" && entry != L"./") {
                    if (!sanitized_path.empty()) sanitized_path.push_back(L';');
                    sanitized_path.append(entry);
                }
                if (semi == std::wstring::npos) break;
                start = semi + 1u;
            }
            if (sanitized_path.empty()) return {};

            DWORD const need = SearchPathW(sanitized_path.c_str(), exe_name.c_str(), L".exe", 0, nullptr, nullptr);
            if (need == 0) return {};
            std::wstring full(static_cast<size_t>(need), L'\0');
            DWORD const wrote =
                SearchPathW(sanitized_path.c_str(), exe_name.c_str(), L".exe", need, full.data(), nullptr);
            if (wrote == 0 || wrote >= need) return {};
            full.resize(wrote);
            return full;
        }

        ProcResult run_process_capture(const std::vector<std::string> &args) {
            ProcResult res;
            if (args.empty()) return res;
            std::wstring const exe_path = resolve_exe_from_path_only(widen_arg_utf8_or_acp(args[0]));
            if (exe_path.empty()) {
                res.spawn_failed = true;
                return res;
            }
            std::wstring cmd;
            append_win32_quoted_arg(cmd, exe_path);
            for (size_t i = 1; i < args.size(); ++i) append_win32_quoted_arg(cmd, widen_arg_utf8_or_acp(args[i]));

            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;
            HANDLE rd_raw = nullptr, wr_raw = nullptr;
            if (!CreatePipe(&rd_raw, &wr_raw, &sa, 0)) {
                res.spawn_failed = true;
                return res;
            }
            WinHandleGuard rd_pipe(rd_raw);
            WinHandleGuard wr_pipe(wr_raw);
            SetHandleInformation(rd_pipe.h, HANDLE_FLAG_INHERIT, 0);

            WinHandleGuard nul_in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdInput = (nul_in.h != INVALID_HANDLE_VALUE) ? nul_in.h : GetStdHandle(STD_INPUT_HANDLE);
            si.hStdOutput = wr_pipe.h;
            si.hStdError = wr_pipe.h;

            PROCESS_INFORMATION pi{};
            std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
            cmd_buf.push_back(L'\0');

            BOOL const ok = CreateProcessW(exe_path.c_str(), cmd_buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                           nullptr, nullptr, &si, &pi);
            // Close child write end in parent immediately so ReadFile reaches EOF when child exits.
            CloseHandle(wr_pipe.h);
            wr_pipe.h = nullptr;

            if (!ok) {
                res.spawn_failed = true;
                return res;
            }
            WinHandleGuard proc_h(pi.hProcess);
            WinHandleGuard th_h(pi.hThread);

            char buf[4096];
            DWORD nread = 0;
            while (ReadFile(rd_pipe.h, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
                res.output.append(buf, static_cast<size_t>(nread));
            }
            WaitForSingleObject(proc_h.h, INFINITE);
            DWORD code = 1;
            if (GetExitCodeProcess(proc_h.h, &code)) {
                res.exit_code = static_cast<int>(code);
            }
            return res;
        }
#else
        ProcResult run_process_capture(const std::vector<std::string> &args) {
            ProcResult res;
            if (args.empty()) return res;
            int pipefd[2]{-1, -1};
            if (pipe(pipefd) != 0) {
                res.spawn_failed = true;
                return res;
            }
            pid_t const pid = fork();
            if (pid < 0) {
                close(pipefd[0]);
                close(pipefd[1]);
                res.spawn_failed = true;
                return res;
            }
            if (pid == 0) {
                close(pipefd[0]);
                dup2(pipefd[1], STDOUT_FILENO);
                dup2(pipefd[1], STDERR_FILENO);
                close(pipefd[1]);
                std::vector<char *> argv_ptrs;
                argv_ptrs.reserve(args.size() + 1u);
                for (const auto &s : args) argv_ptrs.push_back(const_cast<char *>(s.c_str()));
                argv_ptrs.push_back(nullptr);
                execvp(argv_ptrs[0], argv_ptrs.data());
                _exit(127);
            }
            close(pipefd[1]);
            char buf[4096];
            ssize_t n = 0;
            while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
                res.output.append(buf, static_cast<size_t>(n));
            }
            close(pipefd[0]);
            int status = 0;
            if (waitpid(pid, &status, 0) >= 0) {
                if (WIFEXITED(status)) {
                    res.exit_code = WEXITSTATUS(status);
                    if (res.exit_code == 127) res.spawn_failed = true;
                } else {
                    res.exit_code = 128;
                }
            }
            return res;
        }
#endif
    } // namespace

    ProbedAudioInfo probe_with_ffprobe(const std::string &path) {
        ProbedAudioInfo info;
        // JSON keeps the line ends of a tag. The messages of ffprobe would come between it.
        std::vector<std::string> args = {
            "ffprobe",
            "-v",
            "quiet",
            "-show_entries",
            "stream=index,codec_type,codec_name,sample_fmt,bits_per_raw_sample,sample_rate,channels",
            "-show_entries",
            "stream_disposition=attached_pic:stream_tags:format_tags",
            "-of",
            "json",
            path};
        ProcResult const r = run_process_capture(args);
        if (r.spawn_failed || r.exit_code != 0) return info;
        try {
            info.probe = parse_json(r.output);
        } catch (const std::runtime_error &) {
            return info;
        }
        info.ok = true;
        for (const auto &stream : info.probe.at("streams").items) {
            if (stream.at("codec_type").text != "audio") continue;
            auto const number = [&stream](std::string_view key) -> int {
                std::string const &s = stream.at(key).text;
                char *end = nullptr;
                long const val = std::strtol(s.c_str(), &end, 10);
                return (end != s.c_str() && val >= 0 && val <= 10000000L) ? static_cast<int>(val) : 0;
            };
            info.codec_name = to_lower_ascii(stream.at("codec_name").text);
            info.sample_fmt = to_lower_ascii(stream.at("sample_fmt").text);
            info.bits_per_raw_sample = number("bits_per_raw_sample");
            info.sample_rate = number("sample_rate");
            info.channels = number("channels");
            break;
        }
        return info;
    }

    ForeignTags read_tags_beside_ffmpeg(const std::string &path, const ProbedAudioInfo &probed) {
        std::ifstream file(path_from_utf8(path), std::ios::binary);
        ForeignTags found = read_foreign_tags(file);
        if (!found.empty()) return found;
        return tags_from_ffprobe(probed.probe, [&path](const std::string &stream) {
            TempWavGuard picture;
            picture.path = make_unique_temp_path("_picture");
            ProcResult const r = run_process_capture({"ffmpeg", "-nostdin", "-y", "-hide_banner", "-loglevel", "error",
                                                      "-i", path, "-map", "0:" + stream, "-c", "copy", "-frames:v", "1",
                                                      "-f", "rawvideo", picture.path});
            return r.exit_code == 0 ? slurp_file_or_stdin(picture.path) : std::vector<uint8_t>();
        });
    }

    bool is_lossy_codec_name(const std::string &cn) {
        return cn == "mp3" || cn == "mp2" || cn == "mp1" || cn == "opus" || cn == "vorbis" || cn == "aac" ||
               cn == "ac3" || cn == "eac3" || cn == "wmav1" || cn == "wmav2" || cn == "wmapro" ||
               cn.rfind("mpc", 0u) == 0u || cn.rfind("amr", 0u) == 0u || cn == "qoa" || cn == "pcm_mulaw" ||
               cn == "pcm_alaw" || cn.rfind("adpcm_", 0u) == 0u;
    }

    // The sample format of the WAV file that FFmpeg writes. Throws when the target cannot hold the source.
    static std::string choose_pcm_codec(AudioFormat in_fmt, const TranscodeOptions &opts, const ProbedAudioInfo &pr) {
        std::string pcm_codec = "pcm_s24le";
        if (opts.target_pcm_bits != 0) {
            if (opts.target_pcm_bits == 8)
                pcm_codec = "pcm_u8";
            else if (opts.target_pcm_bits == 16)
                pcm_codec = "pcm_s16le";
            else if (opts.target_pcm_bits == 24)
                pcm_codec = "pcm_s24le";
            else if (opts.target_pcm_bits == 32)
                pcm_codec = "pcm_s32le";
            else
                throw std::runtime_error("Invalid --pcm-bits value (expected 8, 16, 24, or 32)");
        } else {
            bool const src_lossy = is_lossy_format(in_fmt) || (pr.ok && is_lossy_codec_name(pr.codec_name));
            if (src_lossy && pr.codec_name != "alac") {
                // Lossy MDCT/CELT decoders synthesize floating-point samples with no intrinsic integer width;
                // 24-bit integer PCM preserves 144 dB dynamic range across both TAK 2.3.3 and TAK-X.
                pcm_codec = "pcm_s24le";
            } else if (pr.ok) {
                std::string const &sf = pr.sample_fmt;
                int const rb = pr.bits_per_raw_sample;
                if (sf == "flt" || sf == "fltp") {
                    if (opts.target_is_tak233 && !opts.target_is_lossy_tak) {
                        throw std::runtime_error(
                            "Input is 32-bit IEEE float, but TAK 2.3.3 lossless requires 8/16/24-bit integer PCM; "
                            "use -x (.takx) for bit-exact Float32 lossless, or pass --pcm-bits=24 or -lossy");
                    }
                    pcm_codec = "pcm_f32le";
                } else if (sf == "dbl" || sf == "dblp") {
                    if (opts.target_is_tak233) {
                        if (opts.target_is_lossy_tak) {
                            pcm_codec = "pcm_f32le";
                        } else {
                            throw std::runtime_error(
                                "Input is 64-bit IEEE float, but TAK 2.3.3 lossless requires 8/16/24-bit integer PCM; "
                                "use -x (.takx) for bit-exact Float64 lossless, or pass --pcm-bits=24");
                        }
                    } else {
                        pcm_codec = "pcm_f64le";
                    }
                } else if (sf == "u8" || sf == "u8p" || rb == 8) {
                    pcm_codec = "pcm_u8";
                } else if (sf == "s16" || sf == "s16p" || rb == 16) {
                    pcm_codec = "pcm_s16le";
                } else if (rb == 24 || (rb > 16 && rb < 24)) {
                    pcm_codec = "pcm_s24le";
                } else if (sf == "s32" || sf == "s32p" || rb == 32) {
                    pcm_codec = "pcm_s32le";
                }
            }
        }
        return pcm_codec;
    }

    DecodedAudio probe_ffmpeg_output(const std::string &input_path, AudioFormat in_fmt, const TranscodeOptions &opts) {
        ProbedAudioInfo const pr = probe_with_ffprobe(input_path);
        if (!pr.ok || pr.channels < 1 || pr.sample_rate < 1) {
            throw std::runtime_error("FFmpeg cannot read this file, or is not installed (required for " +
                                     format_display_name(in_fmt) + " decoding)");
        }
        std::string const codec = choose_pcm_codec(in_fmt, opts, pr);
        DecodedAudio out;
        out.kind = (codec == "pcm_u8")      ? PcmKind::Int8
                   : (codec == "pcm_s16le") ? PcmKind::Int16
                   : (codec == "pcm_s24le") ? PcmKind::Int24
                   : (codec == "pcm_s32le") ? PcmKind::Int32
                   : (codec == "pcm_f32le") ? PcmKind::Float32
                                            : PcmKind::Float64;
        out.channels = static_cast<uint16_t>(std::min(pr.channels, 65535));
        out.sample_rate = static_cast<uint32_t>(pr.sample_rate);
        out.num_frames = 1u;
        out.wav_pcm.resize(static_cast<size_t>(out.channels) * (pcm_kind_bits(out.kind) / 8u));
        return out;
    }

    void ffmpeg_decode_to_wav(const std::string &input_path, AudioFormat in_fmt, const TranscodeOptions &opts,
                              const std::string &wav_out_path, std::map<std::string, std::string> &tags_out) {
        TempWavGuard stdin_tmp;
        std::string eff_in = input_path;
        if (input_path == "-") {
            auto const bytes = slurp_file_or_stdin("-");
            std::string ext = default_extension_for_format(in_fmt);
            if (ext.empty()) ext = ".bin";
            stdin_tmp.path = make_unique_temp_path("_stdin" + ext);
            std::ofstream ofs(stdin_tmp.path, std::ios::binary | std::ios::trunc);
            if (!ofs) throw std::runtime_error("Cannot stage stdin audio to temporary file");
            if (!bytes.empty()) {
                ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            }
            ofs.close();
            eff_in = stdin_tmp.path;
        }

        ProbedAudioInfo const pr = probe_with_ffprobe(eff_in);
        if (opts.copy_tags) {
            take_foreign_tags(read_tags_beside_ffmpeg(eff_in, pr), input_path, opts, tags_out);
        }

        std::string const pcm_codec = choose_pcm_codec(in_fmt, opts, pr);

        std::vector<std::string> args = {"ffmpeg", "-nostdin", "-y", "-hide_banner", "-loglevel", "error"};
        if (!opts.in_format_hint.empty() && in_fmt != AudioFormat::M4a && in_fmt != AudioFormat::Alac) {
            std::string const fl = to_lower_ascii(opts.in_format_hint);
            if (fl == "wv")
                args.insert(args.end(), {"-f", "wv"});
            else if (fl == "tta")
                args.insert(args.end(), {"-f", "tta"});
            else if (fl == "ape")
                args.insert(args.end(), {"-f", "ape"});
            else if (fl == "mp3")
                args.insert(args.end(), {"-f", "mp3"});
            else if (fl == "ogg" || fl == "vorbis" || fl == "opus")
                args.insert(args.end(), {"-f", "ogg"});
            else if (fl == "aac")
                args.insert(args.end(), {"-f", "aac"});
            else if (fl == "ac3")
                args.insert(args.end(), {"-f", "ac3"});
            else if (fl == "eac3")
                args.insert(args.end(), {"-f", "eac3"});
        }
        // For these formats an error means that the audio is not the original's. FFmpeg goes on after it, and compares
        // the checksums of .tta and .ape files only when asked. `--backend=ffmpeg` still takes what is left of a .flac.
        std::string const &codec = pr.codec_name;
        bool const lossless = codec == "wavpack" || codec == "tta" || codec == "ape" || codec == "alac" ||
                              (codec == "flac" && opts.backend != BackendPref::FFmpeg) ||
                              (!pr.ok && (in_fmt == AudioFormat::WavPack || in_fmt == AudioFormat::Tta ||
                                          in_fmt == AudioFormat::Ape || in_fmt == AudioFormat::Alac));
        if (lossless) args.insert(args.end(), {"-err_detect", "crccheck"});
        args.insert(args.end(), {"-i", eff_in, "-vn", "-sn", "-dn", "-map_metadata", "-1", "-bitexact", "-rf64", "auto",
                                 "-c:a", pcm_codec, "-f", "wav", wav_out_path});

        ProcResult const r = run_process_capture(args);
        if (r.spawn_failed) {
            throw FfmpegMissing("FFmpeg executable not found on PATH (required for " + format_display_name(in_fmt) +
                                " decoding)");
        }
        if (r.exit_code != 0) {
            throw std::runtime_error("FFmpeg failed decoding '" + input_path + "': " + r.output);
        }
        if (lossless && r.output.find_first_not_of(" \t\r\n") != std::string::npos) {
            throw std::runtime_error("FFmpeg found errors in '" + input_path + "': " + r.output);
        }

        // FFmpeg codecs like WavPack store 24-bit audio inside s32p with 8 zero LSBs and report
        // bits_per_raw_sample=32. Detect exact 24-in-32 padding and losslessly restore Int24.
        if (pcm_codec == "pcm_s32le" && opts.target_pcm_bits == 0) {
            bool const check_24_in_32 =
                (pr.codec_name == "wavpack") || (opts.target_is_tak233 && !opts.target_is_lossy_tak);
            if (check_24_in_32) {
                auto const wbytes = slurp_file_or_stdin(wav_out_path);
                DecodedAudio dec = read_wav_bytes_any(wbytes.data(), wbytes.size());
                if (dec.kind == PcmKind::Int32 && !dec.wav_pcm.empty()) {
                    bool all_low8_zero = true;
                    for (size_t i = 0; i < dec.wav_pcm.size(); i += 4u) {
                        if (dec.wav_pcm[i] != 0u) {
                            all_low8_zero = false;
                            break;
                        }
                    }
                    if (all_low8_zero) {
                        size_t const nsamp = dec.wav_pcm.size() / 4u;
                        std::vector<uint8_t> p24(nsamp * 3u);
                        for (size_t i = 0; i < nsamp; ++i) {
                            p24[i * 3u + 0u] = dec.wav_pcm[i * 4u + 1u];
                            p24[i * 3u + 1u] = dec.wav_pcm[i * 4u + 2u];
                            p24[i * 3u + 2u] = dec.wav_pcm[i * 4u + 3u];
                        }
                        dec.kind = PcmKind::Int24;
                        dec.wav_pcm = std::move(p24);
                        write_canonical_wav_file(wav_out_path, dec);
                    } else if (opts.target_is_tak233 && !opts.target_is_lossy_tak) {
                        throw std::runtime_error(
                            "Input is 32-bit integer lossless, but TAK 2.3.3 lossless supports up to 24-bit PCM; "
                            "use -x (.takx) for bit-exact 32-bit lossless, or pass --pcm-bits=24 or -lossy");
                    }
                }
            }
        }
    }

    void ffmpeg_encode_from_wav(const std::string &wav_in_path, const std::string &output_path, AudioFormat out_fmt,
                                const TranscodeOptions &opts, const std::map<std::string, std::string> &tags) {
        std::string muxer;
        std::string codec = to_lower_ascii(opts.out_codec);
        bool const want_aac_in_m4a =
            (out_fmt == AudioFormat::M4a) && (codec == "aac" || !opts.bitrate.empty() || opts.vbr_quality >= 0);

        switch (out_fmt) {
        case AudioFormat::Flac:
            muxer = "flac";
            if (codec.empty()) codec = "flac";
            break;
        case AudioFormat::WavPack:
            muxer = "wv";
            if (codec.empty()) codec = "wavpack";
            break;
        case AudioFormat::Alac:
            muxer = "ipod";
            if (codec.empty() || codec == "alac") codec = "alac";
            break;
        case AudioFormat::M4a:
            muxer = "ipod";
            if (codec.empty()) codec = want_aac_in_m4a ? "aac" : "alac";
            break;
        case AudioFormat::Tta:
            muxer = "tta";
            if (codec.empty()) codec = "tta";
            break;
        case AudioFormat::Ape:
            throw std::runtime_error(
                "Monkey's Audio (.ape) encoding is not supported by FFmpeg (decoding .ape -> .tak/.takx IS supported)");
        case AudioFormat::Mp3:
            muxer = "mp3";
            if (codec.empty() || codec == "mp3") codec = "libmp3lame";
            break;
        case AudioFormat::Opus:
            muxer = "opus";
            if (codec.empty() || codec == "opus") codec = "libopus";
            break;
        case AudioFormat::Vorbis:
            muxer = "ogg";
            if (codec.empty() || codec == "vorbis")
                codec = "libvorbis";
            else if (codec == "flac")
                codec = "flac";
            else if (codec == "opus")
                codec = "libopus";
            break;
        case AudioFormat::Aac:
            muxer = "adts";
            if (codec.empty()) codec = "aac";
            break;
        case AudioFormat::Ac3:
            muxer = "ac3";
            if (codec.empty()) codec = "ac3";
            break;
        case AudioFormat::Eac3:
            muxer = "eac3";
            if (codec.empty()) codec = "eac3";
            break;
        case AudioFormat::Mp2:
            muxer = "mp2";
            if (codec.empty()) codec = "mp2";
            break;
        case AudioFormat::Wma:
            muxer = "asf";
            if (codec.empty() || codec == "wma") codec = "wmav2";
            break;
        case AudioFormat::Wav:
            muxer = "wav";
            if (codec.empty()) codec = "pcm_s16le";
            break;
        case AudioFormat::Rf64:
            muxer = "wav";
            if (codec.empty()) codec = "pcm_s24le";
            break;
        case AudioFormat::Wave64:
            muxer = "w64";
            if (codec.empty()) codec = "pcm_s24le";
            break;
        case AudioFormat::Aiff:
            muxer = "aiff";
            if (codec.empty()) codec = "pcm_s24be";
            break;
        case AudioFormat::Caf:
            muxer = "caf";
            if (codec.empty()) codec = "pcm_s24be";
            break;
        case AudioFormat::Au:
            muxer = "au";
            if (codec.empty()) codec = "pcm_s16be";
            break;
        default:
            if (codec.empty()) {
                throw std::runtime_error("Unsupported output audio format for FFmpeg backend");
            }
            break;
        }

        // Probe source WAV to clamp sample rate / bit depth if target codec requires it
        ProbedAudioInfo const wpr = probe_with_ffprobe(wav_in_path);

        TempWavGuard stdout_tmp;
        std::string eff_out = output_path;
        if (output_path == "-") {
            std::string ext = default_extension_for_format(out_fmt);
            if (ext.empty()) ext = ".out";
            stdout_tmp.path = make_unique_temp_path("_stdout" + ext);
            eff_out = stdout_tmp.path;
        }

        std::vector<std::string> args = {"ffmpeg",    "-nostdin", "-y",  "-hide_banner", "-loglevel", "error", "-i",
                                         wav_in_path, "-vn",      "-sn", "-dn",          "-c:a",      codec};

        if (codec == "flac") {
            int const cl = (opts.preset <= 0)
                               ? 1
                               : ((opts.preset == 1) ? 4 : ((opts.preset == 2) ? 5 : ((opts.preset == 3) ? 8 : 12)));
            args.insert(args.end(), {"-compression_level", std::to_string(cl)});
        } else if (codec == "wavpack") {
            int const cl = (opts.preset <= 0)
                               ? 0
                               : ((opts.preset == 1) ? 1 : ((opts.preset == 2) ? 2 : ((opts.preset == 3) ? 4 : 6)));
            args.insert(args.end(), {"-compression_level", std::to_string(cl)});
            if (wpr.ok && wpr.sample_fmt == "dbl") {
                args.insert(args.end(), {"-sample_fmt", "fltp"});
            }
        } else if (codec == "alac") {
            // FFmpeg ALAC supports s16p (16-bit) and s32p (24-bit)
            if (wpr.ok && (wpr.sample_fmt == "u8" || wpr.bits_per_raw_sample == 8)) {
                args.insert(args.end(), {"-sample_fmt", "s16p"});
            } else if (wpr.ok &&
                       (wpr.sample_fmt == "flt" || wpr.sample_fmt == "dbl" || wpr.bits_per_raw_sample == 32)) {
                args.insert(args.end(), {"-sample_fmt", "s32p", "-bits_per_raw_sample", "24"});
            }
        } else if (codec == "libmp3lame") {
            if (!opts.bitrate.empty()) {
                args.insert(args.end(), {"-b:a", opts.bitrate});
            } else if (opts.vbr_quality >= 0) {
                args.insert(args.end(), {"-q:a", std::to_string(std::clamp(opts.vbr_quality, 0, 9))});
            } else {
                args.insert(args.end(), {"-q:a", "2"}); // LAME -V2 (~190 kbps transparent VBR)
            }
        } else if (codec == "libopus" || codec == "opus") {
            args.insert(args.end(), {"-b:a", opts.bitrate.empty() ? "128k" : opts.bitrate});
        } else if (codec == "libvorbis" || codec == "vorbis") {
            if (!opts.bitrate.empty()) {
                args.insert(args.end(), {"-b:a", opts.bitrate});
            } else {
                int const qv = (opts.vbr_quality >= 0) ? std::clamp(opts.vbr_quality, 0, 10) : 6;
                args.insert(args.end(), {"-q:a", std::to_string(qv)});
            }
        } else if (codec == "aac") {
            if (!opts.bitrate.empty()) {
                args.insert(args.end(), {"-b:a", opts.bitrate});
            } else {
                args.insert(args.end(), {"-b:a", "192k"});
            }
        } else if (codec == "ac3" || codec == "eac3") {
            args.insert(args.end(), {"-b:a", opts.bitrate.empty() ? "384k" : opts.bitrate});
            if (wpr.ok && wpr.sample_rate > 48000) {
                args.insert(args.end(), {"-ar", "48000"});
            }
        } else if (codec == "mp2") {
            args.insert(args.end(), {"-b:a", opts.bitrate.empty() ? "256k" : opts.bitrate});
            if (wpr.ok && wpr.sample_rate > 48000) {
                args.insert(args.end(), {"-ar", "48000"});
            }
        } else if (codec == "wmav2" || codec == "wmav1") {
            args.insert(args.end(), {"-b:a", opts.bitrate.empty() ? "192k" : opts.bitrate});
        } else if (!opts.bitrate.empty()) {
            args.insert(args.end(), {"-b:a", opts.bitrate});
        }

        if (opts.target_pcm_bits != 0 &&
            (out_fmt == AudioFormat::WavPack || out_fmt == AudioFormat::Flac || out_fmt == AudioFormat::Tta ||
             out_fmt == AudioFormat::Alac || (out_fmt == AudioFormat::M4a && codec == "alac"))) {
            if (opts.target_pcm_bits == 16) {
                args.insert(args.end(), {"-sample_fmt", (codec == "wavpack" || codec == "alac") ? "s16p" : "s16"});
            }
        }

        bool patch_tags = false; // FFmpeg takes neither repeated tags nor pictures as arguments
        auto const named_tags = names_for_ffmpeg(tags, out_fmt);
        if (opts.copy_tags) {
            for (const auto &[k, v] : named_tags) {
                std::string const clean_k = strip_nul_bytes(k);
                if (clean_k.empty()) continue;
                // Base64 pictures and cue sheets can exceed OS per-argument limits (e.g., Linux
                // MAX_ARG_STRLEN / Windows command line) and are not text tags.
                std::string const lower_k = to_lower_ascii(clean_k);
                if (lower_k == "metadata_block_picture" || split_multivalue_tag_parts(v).size() >= 2u ||
                    (lower_k == "lyrics" && out_fmt == AudioFormat::Mp3)) {
                    patch_tags = true;
                }
                if (is_binary_block_tag(lower_k)) continue;
                std::string const clean_v = sanitize_ffmpeg_metadata_value(v);
                std::string kv;
                kv.reserve(clean_k.size() + 1u + clean_v.size());
                kv.append(clean_k);
                kv.push_back('=');
                kv.append(clean_v);
                args.emplace_back("-metadata");
                args.push_back(std::move(kv));
            }
        }
        if (!muxer.empty()) {
            args.insert(args.end(), {"-f", muxer});
        }
        TempWavGuard file_tmp;
        std::string target_out = eff_out;
        if (output_path != "-") {
            std::filesystem::path const p(output_path);
            std::string const ext = p.extension().string();
            std::string const stem_path = (p.parent_path() / p.stem()).string();
            static std::atomic<uint64_t> ff_seq{0};
            file_tmp.path = stem_path + ".takio_fftmp_" + std::to_string(++ff_seq) + ext;
            target_out = file_tmp.path;
        }
        args.push_back(target_out);

        ProcResult const r = run_process_capture(args);
        if (r.spawn_failed) {
            throw std::runtime_error("FFmpeg executable not found on PATH (required for " +
                                     format_display_name(out_fmt) + " encoding)");
        }
        if (r.exit_code != 0) {
            throw std::runtime_error("FFmpeg failed encoding '" + output_path + "': " + r.output);
        }
        if (patch_tags &&
            (out_fmt == AudioFormat::Mp3 || out_fmt == AudioFormat::M4a || out_fmt == AudioFormat::Alac)) {
            size_t left_out = 0u;
            (void)patch_tags_in_file(target_out, out_fmt, named_tags, left_out);
            if (left_out > 0u) {
                emit_warning(opts, "Warning: " + std::to_string(left_out) + " embedded picture(s) not written to '" +
                                       output_path + "'" +
                                       (out_fmt == AudioFormat::Mp3 ? "." : "; M4A files take JPEG and PNG pictures."));
            }
        }
        if (output_path == "-") {
            stream_file_to_stdout(stdout_tmp.path);
        } else {
            std::error_code ec;
            std::filesystem::rename(file_tmp.path, output_path, ec);
            if (ec) {
                throw std::runtime_error("Failed to finalize FFmpeg output '" + output_path + "': " + ec.message());
            }
            file_tmp.path.clear();
        }
    }

    bool is_native_readable_format(AudioFormat f) noexcept {
        switch (f) {
        case AudioFormat::Wav:
        case AudioFormat::Rf64:
        case AudioFormat::Wave64:
        case AudioFormat::Aiff:
        case AudioFormat::Caf:
        case AudioFormat::Au:
        case AudioFormat::Raw:
        case AudioFormat::Ulaw:
        case AudioFormat::Alaw:
        case AudioFormat::Qoa:
        case AudioFormat::Flac:
            return true;
        default:
            return false;
        }
    }

    bool is_native_writable_format(AudioFormat f, const std::string &out_codec) noexcept {
        std::string const oc = to_lower_ascii(out_codec);
        switch (f) {
        case AudioFormat::Wav:
        case AudioFormat::Rf64:
            return oc.empty() || oc == "pcm" || oc == "ulaw" || oc == "mulaw" || oc == "alaw" || oc == "adpcm" ||
                   oc == "ima_adpcm";
        case AudioFormat::Wave64:
            return oc.empty() || oc == "pcm";
        case AudioFormat::Aiff:
        case AudioFormat::Caf:
        case AudioFormat::Au:
            return oc.empty() || oc == "pcm" || oc == "ulaw" || oc == "mulaw" || oc == "alaw" || oc == "sowt" ||
                   oc == "twos" || oc == "fl32" || oc == "fl64";
        case AudioFormat::Raw:
        case AudioFormat::Ulaw:
        case AudioFormat::Alaw:
        case AudioFormat::Qoa:
            return true;
        case AudioFormat::Flac:
            return oc.empty() || oc == "flac";
        default:
            return false;
        }
    }

} // namespace takio::detail
