// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/ape_tag.cpp
#include "tak_encoder/ape_tag.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace takenc {
    namespace {
        constexpr uint32_t kMaxApeTagSize = 64u * 1024u * 1024u;

        void write_le32(std::vector<uint8_t> &out, const uint32_t val) {
            out.push_back(static_cast<uint8_t>(val & 0xFFu));
            out.push_back(static_cast<uint8_t>((val >> 8) & 0xFFu));
            out.push_back(static_cast<uint8_t>((val >> 16) & 0xFFu));
            out.push_back(static_cast<uint8_t>((val >> 24) & 0xFFu));
        }

        uint32_t read_le32(const uint8_t *p) {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }
    } // namespace

    void ApeTagWriter::add_item(const std::string &key, const std::string &value) {
        items[key] = value;
    }

    std::vector<uint8_t> ApeTagWriter::generate() const {
        if (items.empty()) return {};

        std::vector<uint8_t> items_data;

        for (const auto &pair : items) {
            if (pair.second.size() > std::numeric_limits<uint32_t>::max()) {
                throw std::runtime_error("APE tag item exceeds 32-bit size limit");
            }
            const uint32_t val_size = static_cast<uint32_t>(pair.second.size());
            constexpr uint32_t flags = 0; // UTF-8 string, Read-Write

            // Write Value Size
            write_le32(items_data, val_size);
            // Write Flags
            write_le32(items_data, flags);
            // Write Key (ASCII + \0)
            for (const char c : pair.first) items_data.push_back(static_cast<uint8_t>(c));
            items_data.push_back(0);
            // Write Value
            for (const char c : pair.second) items_data.push_back(static_cast<uint8_t>(c));
        }

        if (items_data.size() > std::numeric_limits<uint32_t>::max() - 32u) {
            throw std::runtime_error("APE tag exceeds 32-bit size limit");
        }
        const uint32_t tag_size = static_cast<uint32_t>(items_data.size()) + 32u; // size of items + footer
        const uint32_t item_count = static_cast<uint32_t>(items.size());

        std::vector<uint8_t> out;
        out.reserve(64u + items_data.size());

        // Header
        constexpr char magic[8] = {'A', 'P', 'E', 'T', 'A', 'G', 'E', 'X'};
        for (int i = 0; i < 8; i++) out.push_back(static_cast<uint8_t>(magic[i]));
        write_le32(out, 2000u); // Version
        write_le32(out, tag_size);
        write_le32(out, item_count);
        write_le32(out, 0xA0000000u); // Contains Header | Is Header
        for (int i = 0; i < 8; i++) out.push_back(0);

        // Items
        out.insert(out.end(), items_data.begin(), items_data.end());

        // Footer
        for (int i = 0; i < 8; i++) out.push_back(static_cast<uint8_t>(magic[i]));
        write_le32(out, 2000u); // Version
        write_le32(out, tag_size);
        write_le32(out, item_count);
        write_le32(out, 0x80000000u); // Contains Header | Is NOT Header
        for (int i = 0; i < 8; i++) out.push_back(0);

        return out;
    }

    uint64_t ApeTagReader::size_at_end(std::istream &is) {
        is.clear();
        is.seekg(0, std::ios::end);
        auto const file_size = static_cast<uint64_t>(is.tellg());
        uint8_t footer[32]{};
        if (!is || file_size < sizeof(footer)) return 0u;
        is.seekg(-32, std::ios::end);
        is.read(reinterpret_cast<char *>(footer), sizeof(footer));
        uint32_t const flags = read_le32(footer + 20);
        if (!is || std::memcmp(footer, "APETAGEX", 8) != 0 || (flags & 0x20000000u) != 0u) return 0u;
        uint64_t const size = read_le32(footer + 12) + ((flags & 0x80000000u) != 0u ? 32ull : 0ull);
        return size <= file_size ? size : 0u;
    }

    ApeTag ApeTagReader::read_from_stream(std::istream &is) {
        ApeTag tag;
        is.clear();
        is.seekg(0, std::ios::end);
        std::streampos const file_size = is.tellg();
        if (file_size < 32) return tag;

        is.seekg(-32, std::ios::end);
        uint8_t footer[32];
        is.read(reinterpret_cast<char *>(footer), 32);
        if (!is || is.gcount() != 32) return tag;

        if (std::memcmp(footer, "APETAGEX", 8) != 0) return tag;

        uint32_t const version = read_le32(footer + 8);
        uint32_t const size = read_le32(footer + 12);
        uint32_t const item_count = read_le32(footer + 16);
        uint32_t const flags = read_le32(footer + 20);

        // Reject unsupported versions, headers masquerading as footers, or
        // oversized/truncated tags.
        if (version != 2000u && version != 1000u) return tag;
        if ((flags & 0x20000000u) != 0u) return tag; // Bit 29 = is header
        if (size < 32u || size > kMaxApeTagSize || static_cast<std::streamoff>(size) > file_size) return tag;

        uint32_t const payload_size = size - 32u;
        // Each valid item takes at least 8 bytes header + 1 NUL byte.
        if (payload_size == 0u || item_count == 0u || item_count > payload_size / 9u) return tag;

        is.seekg(-static_cast<std::streamoff>(size), std::ios::end);
        std::vector<uint8_t> payload(payload_size);
        is.read(reinterpret_cast<char *>(payload.data()), static_cast<std::streamsize>(payload_size));
        if (!is || static_cast<uint32_t>(is.gcount()) != payload_size) return tag;

        size_t pos = 0;
        for (uint32_t i = 0; i < item_count && payload_size - pos >= 8u; i++) {
            uint32_t const item_len = read_le32(&payload[pos]);
            pos += 8; // skip len + flags

            std::string key;
            while (pos < payload_size && payload[pos] != 0) {
                key.push_back(static_cast<char>(payload[pos]));
                pos++;
            }
            // A key without its NUL terminator is malformed; the old code then
            // stepped past the buffer and could read out of bounds.
            if (pos >= payload_size) return tag;
            pos++; // skip null

            if (item_len <= payload_size - pos) {
                ApeTagItem item;
                item.key = std::move(key);
                item.value.assign(payload.begin() + static_cast<ptrdiff_t>(pos),
                                  payload.begin() + static_cast<ptrdiff_t>(pos + item_len));
                tag.items.push_back(std::move(item));
                pos += item_len;
            } else {
                break;
            }
        }

        return tag;
    }

    bool ApeTagReader::is_cut_off(std::istream &is, uint64_t offset) {
        is.clear();
        is.seekg(0, std::ios::end);
        std::streamoff const size = is.tellg();
        if (size <= 0 || offset >= static_cast<uint64_t>(size)) return false;
        uint64_t const left = static_cast<uint64_t>(size) - offset;

        uint8_t head[32];
        size_t const have = static_cast<size_t>(std::min<uint64_t>(left, sizeof(head)));
        is.seekg(static_cast<std::streamoff>(offset));
        is.read(reinterpret_cast<char *>(head), static_cast<std::streamsize>(have));
        if (!is || std::memcmp(head, "APETAGEX", std::min<size_t>(have, 8u)) != 0) return false;
        if (have < sizeof(head)) return true;
        // Without bit 29 it is the footer of an empty tag, which has no more than that. A header does not count itself.
        bool const is_header = (read_le32(head + 20) & 0x20000000u) != 0u;
        return is_header && left - sizeof(head) < read_le32(head + 12);
    }
} // namespace takenc
