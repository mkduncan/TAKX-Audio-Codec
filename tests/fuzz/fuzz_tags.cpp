// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "audio_transcoder_internal.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {
    // What every reader promises, whatever the file holds
    void check(const takio::detail::ForeignTags &found) {
        size_t bytes = 0u;
        std::set<std::string> keys;
        for (const auto &[key, value] : found.tags) {
            if (key.empty() || key.find('=') != std::string::npos || key.find('\0') != std::string::npos) std::abort();
            if (value.empty() || !keys.insert(takio::detail::to_lower_ascii(key)).second) std::abort();
            bytes += value.size();
        }
        if (bytes > (64u << 20)) std::abort();
        for (const auto &[name, count] : found.fields_left_out) {
            if (count == 0u) std::abort();
        }
    }
} // namespace

// The tags of music files: ID3, APE, Vorbis comments, RIFF INFO, AIFF, CAF and MP4, and the JSON text of ffprobe
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0u || size > (1u << 20)) return 0;
    std::string const text(reinterpret_cast<const char *>(data), size);
    std::istringstream file(text);
    auto found = takio::detail::read_foreign_tags(file);
    check(found);

    takio::TranscodeOptions opts;
    std::vector<std::string> warnings;
    opts.warnings = &warnings;
    std::map<std::string, std::string> taken;
    takio::detail::take_foreign_tags(std::move(found), "f", opts, taken);
    if (warnings.size() > 1u) std::abort();

    if (text[0] == '{') {
        try {
            auto const probe = takio::detail::parse_json(text);
            check(takio::detail::tags_from_ffprobe(
                probe, [data, size](const std::string &) { return std::vector<uint8_t>(data, data + size); }));
        } catch (const std::exception &e) {
            (void)e;
        }
    }
    return 0;
}
