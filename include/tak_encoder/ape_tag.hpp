// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/include/tak_encoder/ape_tag.hpp
#pragma once

#include <cstdint>
#include <istream>
#include <map>
#include <string>
#include <vector>

namespace takenc {
    class ApeTagWriter {
      public:
        void add_item(const std::string &key, const std::string &value);

        // Generates the full APEv2 tag (Header + Items + Footer) matching takc.exe
        [[nodiscard]] std::vector<uint8_t> generate() const;

      private:
        std::map<std::string, std::string> items;
    };

    struct ApeTagItem {
        std::string key;
        std::vector<uint8_t> value;
    };

    class ApeTag {
      public:
        std::vector<ApeTagItem> items;
    };

    class ApeTagReader {
      public:
        static ApeTag read_from_stream(std::istream &is);
        // The size of the tag block at the end of the stream, with its header; 0 when there is none.
        static uint64_t size_at_end(std::istream &is);
        // Whether the stream ends within the tag block that starts at `offset`. False when no tag block starts there.
        static bool is_cut_off(std::istream &is, uint64_t offset);
    };
} // namespace takenc
