// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
//
// Reads the tags and pictures of files that are not FLAC, TAK or TAK-X, and names them as FLAC files do. Written from
// the public descriptions of ID3v2.2 to ID3v2.4, APEv2, Vorbis comments in Ogg, RIFF, AIFF, CAF and MP4.
#include "audio_transcoder_internal.hpp"

#include <cstddef>
#include <functional>
#include <iterator>
#include <set>
#include <utility>

namespace takio::detail {

    namespace {
        constexpr uint64_t kMaxTagBytes = 64u << 20; // of one tag in the file
        constexpr size_t kMaxTextBytes = 16u << 20;  // of all text of one file
        constexpr size_t kMaxFields = 20000u;        // of one file, as each value of a repeated one
        constexpr size_t kMaxBoxes = 100000u;        // chunks, pages or boxes looked at
        constexpr uint32_t kFrontCover = 3u;         // picture types are those of ID3 and FLAC
        constexpr uint32_t kOtherPicture = 0u;
        constexpr std::string_view kLinkMime = "-->"; // the picture is only a link
        using Bytes = std::span<const uint8_t>;

        struct NamePair {
            std::string_view from;
            std::string_view to;
        };

        template <size_t N> std::string_view find_name(const NamePair (&names)[N], std::string_view key) {
            for (const auto &name : names) {
                if (name.from == key) return name.to;
            }
            return {};
        }

        // The names of other formats, in lower case and without blanks, underscores and hyphens.
        constexpr NamePair kNames[] = {
            {"albumartist", "ALBUMARTIST"},
            {"albumartistsort", "ALBUMARTISTSORT"},
            {"albumsort", "ALBUMSORT"},
            {"artistsort", "ARTISTSORT"},
            {"composersort", "COMPOSERSORT"},
            {"titlesort", "TITLESORT"},
            {"album", "ALBUM"},
            {"artist", "ARTIST"},
            {"title", "TITLE"},
            {"genre", "GENRE"},
            {"date", "DATE"},
            {"year", "DATE"},
            {"composer", "COMPOSER"},
            {"conductor", "CONDUCTOR"},
            {"lyricist", "LYRICIST"},
            {"performer", "PERFORMER"},
            {"mixartist", "REMIXER"},
            {"remixer", "REMIXER"},
            {"arranger", "ARRANGER"},
            {"producer", "PRODUCER"},
            {"comment", "COMMENT"},
            {"description", "DESCRIPTION"},
            {"lyrics", "LYRICS"},
            {"unsyncedlyrics", "LYRICS"},
            {"copyright", "COPYRIGHT"},
            {"publisher", "ORGANIZATION"},
            {"organization", "ORGANIZATION"},
            {"label", "LABEL"},
            {"catalognumber", "CATALOGNUMBER"},
            {"barcode", "BARCODE"},
            {"isrc", "ISRC"},
            {"grouping", "GROUPING"},
            {"subtitle", "SUBTITLE"},
            {"discsubtitle", "DISCSUBTITLE"},
            {"compilation", "COMPILATION"},
            {"bpm", "BPM"},
            {"mood", "MOOD"},
            {"media", "MEDIA"},
            {"language", "LANGUAGE"},
            {"encodedby", "ENCODEDBY"},
            {"originaldate", "ORIGINALDATE"},
            {"originalyear", "ORIGINALYEAR"},
            {"cuesheet", "CUESHEET"},
            {"track", "TRACKNUMBER"},
            {"tracknumber", "TRACKNUMBER"},
            {"tracktotal", "TRACKTOTAL"},
            {"totaltracks", "TRACKTOTAL"},
            {"disc", "DISCNUMBER"},
            {"discnumber", "DISCNUMBER"},
            {"disctotal", "DISCTOTAL"},
            {"totaldiscs", "DISCTOTAL"},
            {"musicbrainzalbumid", "MUSICBRAINZ_ALBUMID"},
            {"musicbrainzartistid", "MUSICBRAINZ_ARTISTID"},
            {"musicbrainzalbumartistid", "MUSICBRAINZ_ALBUMARTISTID"},
            {"musicbrainztrackid", "MUSICBRAINZ_TRACKID"},
            {"musicbrainzreleasetrackid", "MUSICBRAINZ_RELEASETRACKID"},
            {"musicbrainzreleasegroupid", "MUSICBRAINZ_RELEASEGROUPID"},
            {"musicbrainzdiscid", "MUSICBRAINZ_DISCID"},
            {"musicbrainzworkid", "MUSICBRAINZ_WORKID"},
            {"acoustidid", "ACOUSTID_ID"},
            {"acoustidfingerprint", "ACOUSTID_FINGERPRINT"},
        };

        constexpr NamePair kId3Names[] = {
            {"TIT1", "GROUPING"},     {"TIT2", "TITLE"},        {"TIT3", "SUBTITLE"},
            {"TALB", "ALBUM"},        {"TPE1", "ARTIST"},       {"TPE2", "ALBUMARTIST"},
            {"TPE3", "CONDUCTOR"},    {"TPE4", "REMIXER"},      {"TCOM", "COMPOSER"},
            {"TEXT", "LYRICIST"},     {"TLAN", "LANGUAGE"},     {"TCON", "GENRE"},
            {"TRCK", "TRACKNUMBER"},  {"TPOS", "DISCNUMBER"},   {"TDRC", "DATE"},
            {"TDOR", "ORIGINALDATE"}, {"TORY", "ORIGINALDATE"}, {"TBPM", "BPM"},
            {"TKEY", "KEY"},          {"TMOO", "MOOD"},         {"TMED", "MEDIA"},
            {"TSRC", "ISRC"},         {"TSST", "DISCSUBTITLE"}, {"TSOA", "ALBUMSORT"},
            {"TSOP", "ARTISTSORT"},   {"TSOT", "TITLESORT"},    {"TSO2", "ALBUMARTISTSORT"},
            {"TSOC", "COMPOSERSORT"}, {"TCOP", "COPYRIGHT"},    {"TENC", "ENCODEDBY"},
            {"TPUB", "ORGANIZATION"}, {"TCMP", "COMPILATION"},
        };

        // The three letters of ID3v2.2
        constexpr NamePair kId3v22Names[] = {
            {"TT1", "TIT1"}, {"TT2", "TIT2"}, {"TT3", "TIT3"}, {"TAL", "TALB"}, {"TP1", "TPE1"}, {"TP2", "TPE2"},
            {"TP3", "TPE3"}, {"TP4", "TPE4"}, {"TCM", "TCOM"}, {"TXT", "TEXT"}, {"TLA", "TLAN"}, {"TCO", "TCON"},
            {"TRK", "TRCK"}, {"TPA", "TPOS"}, {"TYE", "TYER"}, {"TDA", "TDAT"}, {"TOR", "TORY"}, {"TBP", "TBPM"},
            {"TKE", "TKEY"}, {"TMT", "TMED"}, {"TRC", "TSRC"}, {"TSA", "TSOA"}, {"TSP", "TSOP"}, {"TST", "TSOT"},
            {"TS2", "TSO2"}, {"TSC", "TSOC"}, {"TCR", "TCOP"}, {"TEN", "TENC"}, {"TPB", "TPUB"}, {"TCP", "TCMP"},
            {"TSS", "TSSE"}, {"TXX", "TXXX"}, {"COM", "COMM"}, {"ULT", "USLT"}, {"PIC", "APIC"}, {"IPL", "IPLS"},
            {"UFI", "UFID"}, {"WXX", "WXXX"},
        };

        constexpr NamePair kInfoNames[] = {
            {"INAM", "TITLE"},     {"IART", "ARTIST"},   {"IPRD", "ALBUM"},       {"ICMT", "COMMENT"},
            {"ICRD", "DATE"},      {"IGNR", "GENRE"},    {"ITRK", "TRACKNUMBER"}, {"IPRT", "TRACKNUMBER"},
            {"ICOP", "COPYRIGHT"}, {"IENG", "ENGINEER"}, {"IMUS", "COMPOSER"},    {"ILNG", "LANGUAGE"},
            {"ITCH", "ENCODEDBY"}, {"ISRC", "SOURCE"},   {"IWRI", "LYRICIST"},    {"IMED", "MEDIA"},
        };

        constexpr NamePair kAiffNames[] = {
            {"NAME", "TITLE"}, {"AUTH", "ARTIST"}, {"(c) ", "COPYRIGHT"}, {"ANNO", "COMMENT"}};

        constexpr NamePair kMp4Names[] = {
            {"\xA9nam", "TITLE"},
            {"\xA9"
             "ART",
             "ARTIST"},
            {"aART", "ALBUMARTIST"},
            {"\xA9"
             "alb",
             "ALBUM"},
            {"\xA9gen", "GENRE"},
            {"\xA9"
             "day",
             "DATE"},
            {"\xA9wrt", "COMPOSER"},
            {"\xA9"
             "cmt",
             "COMMENT"},
            {"\xA9lyr", "LYRICS"},
            {"\xA9grp", "GROUPING"},
            {"cprt", "COPYRIGHT"},
            {"desc", "DESCRIPTION"},
            {"cpil", "COMPILATION"},
            {"tmpo", "BPM"},
            {"soal", "ALBUMSORT"},
            {"soar", "ARTISTSORT"},
            {"soaa", "ALBUMARTISTSORT"},
            {"sonm", "TITLESORT"},
            {"soco", "COMPOSERSORT"},
        };

        // The numbers of genres in ID3 and MP4: 0 to 79 as in ID3v1, the others as Winamp numbered them.
        constexpr std::string_view kGenres[] = {
            "Blues",
            "Classic Rock",
            "Country",
            "Dance",
            "Disco",
            "Funk",
            "Grunge",
            "Hip-Hop",
            "Jazz",
            "Metal",
            "New Age",
            "Oldies",
            "Other",
            "Pop",
            "R&B",
            "Rap",
            "Reggae",
            "Rock",
            "Techno",
            "Industrial",
            "Alternative",
            "Ska",
            "Death Metal",
            "Pranks",
            "Soundtrack",
            "Euro-Techno",
            "Ambient",
            "Trip-Hop",
            "Vocal",
            "Jazz+Funk",
            "Fusion",
            "Trance",
            "Classical",
            "Instrumental",
            "Acid",
            "House",
            "Game",
            "Sound Clip",
            "Gospel",
            "Noise",
            "Alternative Rock",
            "Bass",
            "Soul",
            "Punk",
            "Space",
            "Meditative",
            "Instrumental Pop",
            "Instrumental Rock",
            "Ethnic",
            "Gothic",
            "Darkwave",
            "Techno-Industrial",
            "Electronic",
            "Pop-Folk",
            "Eurodance",
            "Dream",
            "Southern Rock",
            "Comedy",
            "Cult",
            "Gangsta",
            "Top 40",
            "Christian Rap",
            "Pop/Funk",
            "Jungle",
            "Native American",
            "Cabaret",
            "New Wave",
            "Psychedelic",
            "Rave",
            "Showtunes",
            "Trailer",
            "Lo-Fi",
            "Tribal",
            "Acid Punk",
            "Acid Jazz",
            "Polka",
            "Retro",
            "Musical",
            "Rock & Roll",
            "Hard Rock",
            "Folk",
            "Folk-Rock",
            "National Folk",
            "Swing",
            "Fast Fusion",
            "Bebop",
            "Latin",
            "Revival",
            "Celtic",
            "Bluegrass",
            "Avantgarde",
            "Gothic Rock",
            "Progressive Rock",
            "Psychedelic Rock",
            "Symphonic Rock",
            "Slow Rock",
            "Big Band",
            "Chorus",
            "Easy Listening",
            "Acoustic",
            "Humour",
            "Speech",
            "Chanson",
            "Opera",
            "Chamber Music",
            "Sonata",
            "Symphony",
            "Booty Bass",
            "Primus",
            "Porn Groove",
            "Satire",
            "Slow Jam",
            "Club",
            "Tango",
            "Samba",
            "Folklore",
            "Ballad",
            "Power Ballad",
            "Rhythmic Soul",
            "Freestyle",
            "Duet",
            "Punk Rock",
            "Drum Solo",
            "A Cappella",
            "Euro-House",
            "Dance Hall",
            "Goa",
            "Drum & Bass",
            "Club-House",
            "Hardcore",
            "Terror",
            "Indie",
            "BritPop",
            "Afro-Punk",
            "Polsk Punk",
            "Beat",
            "Christian Gangsta Rap",
            "Heavy Metal",
            "Black Metal",
            "Crossover",
            "Contemporary Christian",
            "Christian Rock",
            "Merengue",
            "Salsa",
            "Thrash Metal",
            "Anime",
            "JPop",
            "Synthpop",
            "Abstract",
            "Art Rock",
            "Baroque",
            "Bhangra",
            "Big Beat",
            "Breakbeat",
            "Chillout",
            "Downtempo",
            "Dub",
            "EBM",
            "Eclectic",
            "Electro",
            "Electroclash",
            "Emo",
            "Experimental",
            "Garage",
            "Global",
            "IDM",
            "Illbient",
            "Industro-Goth",
            "Jam Band",
            "Krautrock",
            "Leftfield",
            "Lounge",
            "Math Rock",
            "New Romantic",
            "Nu-Breakz",
            "Post-Punk",
            "Post-Rock",
            "Psytrance",
            "Shoegaze",
            "Space Rock",
            "Trop Rock",
            "World Music",
            "Neoclassical",
            "Audiobook",
            "Audio Theatre",
            "Neue Deutsche Welle",
            "Podcast",
            "Indie Rock",
            "G-Funk",
            "Dubstep",
            "Garage Rock",
            "Psybient",
        };

        bool is_valid_utf8(std::string_view s) noexcept {
            for (size_t i = 0u; i < s.size();) {
                auto const lead = static_cast<uint8_t>(s[i]);
                size_t const n = lead < 0x80u ? 1u : lead >= 0xF0u ? 4u : lead >= 0xE0u ? 3u : 2u;
                if (lead >= 0x80u && (lead < 0xC2u || lead > 0xF4u)) return false;
                if (n > s.size() - i) return false;
                uint32_t code = n == 1u ? lead : lead & (0x7Fu >> n);
                for (size_t k = 1u; k < n; ++k) {
                    auto const next = static_cast<uint8_t>(s[i + k]);
                    if ((next & 0xC0u) != 0x80u) return false;
                    code = (code << 6) | (next & 0x3Fu);
                }
                if ((n == 3u && code < 0x800u) || (n == 4u && (code < 0x10000u || code > 0x10FFFFu)) ||
                    (code >= 0xD800u && code <= 0xDFFFu)) {
                    return false;
                }
                i += n;
            }
            return true;
        }

        void append_utf8(std::string &out, uint32_t code) {
            if (code > 0x10FFFFu || (code >= 0xD800u && code <= 0xDFFFu)) code = 0xFFFDu;
            if (code < 0x80u) {
                out.push_back(static_cast<char>(code));
                return;
            }
            static constexpr uint32_t kLead[] = {0u, 0xC0u, 0xE0u, 0xF0u};
            int const more = code < 0x800u ? 1 : code < 0x10000u ? 2 : 3;
            out.push_back(static_cast<char>(kLead[more] | (code >> (6 * more))));
            for (int i = more - 1; i >= 0; --i) out.push_back(static_cast<char>(0x80u | ((code >> (6 * i)) & 0x3Fu)));
        }

        std::string text_of(Bytes data) {
            return {reinterpret_cast<const char *>(data.data()), data.size()};
        }

        Bytes bytes_of(std::string_view text) {
            return {reinterpret_cast<const uint8_t *>(text.data()), text.size()};
        }

        std::string from_latin1(Bytes text) {
            std::string out;
            for (uint8_t const byte : text) append_utf8(out, byte);
            return out;
        }

        // Text whose format does not tell its encoding: UTF-8 when it can be that, and Latin-1 otherwise.
        std::string from_unknown(Bytes text) {
            std::string s = text_of(text);
            return is_valid_utf8(s) ? s : from_latin1(text);
        }

        std::string from_utf16(Bytes text, bool big_endian) {
            std::string out;
            auto const unit = [&](size_t i) -> uint32_t {
                return big_endian ? rd_be16(text.data() + i) : rd_le16(text.data() + i);
            };
            for (size_t i = 0u; i + 2u <= text.size(); i += 2u) {
                uint32_t code = unit(i);
                if (code >= 0xD800u && code < 0xDC00u && i + 4u <= text.size() && (unit(i + 2u) & 0xFC00u) == 0xDC00u) {
                    code = 0x10000u + ((code - 0xD800u) << 10) + (unit(i + 2u) - 0xDC00u);
                    i += 2u;
                }
                append_utf8(out, code);
            }
            return out;
        }

        std::vector<std::string> split_values(const std::string &value) {
            std::vector<std::string> out;
            for (size_t start = 0u;;) {
                size_t const nul = value.find('\0', start);
                out.push_back(value.substr(start, nul == std::string::npos ? nul : nul - start));
                if (nul == std::string::npos) break;
                start = nul + 1u;
            }
            while (!out.empty() && out.back().empty()) out.pop_back();
            return out;
        }

        // The MIME type, size and depth of a picture as its own header gives them.
        struct PictureFacts {
            std::string mime;
            uint32_t width = 0u;
            uint32_t height = 0u;
            uint32_t depth = 0u;
        };

        PictureFacts look_at_picture(Bytes data, const std::string &declared_mime) {
            PictureFacts out;
            out.mime = to_lower_ascii(declared_mime);
            if (out.mime == "image/jpg" || out.mime == "jpg") out.mime = "image/jpeg";
            if (out.mime == "png") out.mime = "image/png";
            auto const begins = [&data](std::string_view text) {
                return data.size() >= text.size() && std::memcmp(data.data(), text.data(), text.size()) == 0;
            };
            if (begins(std::string_view("\x89PNG\r\n\x1A\n", 8u))) {
                out.mime = "image/png";
                if (data.size() >= 26u) {
                    static constexpr uint32_t kSamples[] = {1u, 0u, 3u, 1u, 2u, 0u, 4u};
                    out.width = rd_be32(data.data() + 16u);
                    out.height = rd_be32(data.data() + 20u);
                    uint32_t const color = data[25];
                    out.depth = color < std::size(kSamples) ? data[24] * kSamples[color] : 0u;
                    if (color == 3u) out.depth = 24u; // a palette of such colors
                }
            } else if (begins("\xFF\xD8\xFF")) {
                out.mime = "image/jpeg";
                for (size_t pos = 2u; pos + 10u <= data.size() && data[pos] == 0xFFu;) {
                    uint8_t const marker = data[pos + 1u];
                    if (marker >= 0xC0u && marker <= 0xCFu && marker != 0xC4u && marker != 0xC8u && marker != 0xCCu) {
                        out.height = rd_be16(data.data() + pos + 5u);
                        out.width = rd_be16(data.data() + pos + 7u);
                        out.depth = static_cast<uint32_t>(data[pos + 4u]) * data[pos + 9u];
                        break;
                    }
                    pos += (marker == 0xFFu) ? 1u : 2u + rd_be16(data.data() + pos + 2u);
                }
            } else if (begins("GIF8")) {
                out.mime = "image/gif";
            } else if (begins("BM")) {
                out.mime = "image/bmp";
            } else if (begins("RIFF") && data.size() >= 12u && std::memcmp(data.data() + 8u, "WEBP", 4u) == 0) {
                out.mime = "image/webp";
            }
            return out;
        }

        // Takes the tags of one file. Those of an earlier source, such as its ID3 tag, win over those of a later one.
        class TagCollector {
          public:
            void next_source() {
                for (const auto &[key, value] : out_.tags) earlier_.insert(to_lower_ascii(key));
            }

            // Values of one field stay apart. `what` names the field if it cannot be kept.
            void add(const std::string &key, const std::vector<std::string> &values, const std::string &what) {
                for (const auto &value : values) {
                    if (!value.empty() && !add_value(key, value)) leave_out(what);
                }
            }

            // "3/12"
            void add_position(const std::string &number_key, const std::string &total_key,
                              const std::vector<std::string> &values, const std::string &what) {
                for (const auto &value : values) {
                    size_t const slash = value.find('/');
                    add(number_key, {value.substr(0u, slash)}, what);
                    if (slash != std::string::npos) add(total_key, {value.substr(slash + 1u)}, what);
                }
            }

            // By the name that the file has for the field
            void add_named(const std::string &name, const std::vector<std::string> &values) {
                std::string key;
                for (char const c : to_lower_ascii(name)) {
                    if (c != ' ' && c != '_' && c != '-') key.push_back(c);
                }
                if (key == "encoder" || key == "encodersettings") return; // describes the file and not the music
                std::string_view const known = find_name(kNames, key);
                if (known == "TRACKNUMBER") {
                    add_position("TRACKNUMBER", "TRACKTOTAL", values, name);
                } else if (known == "DISCNUMBER") {
                    add_position("DISCNUMBER", "DISCTOTAL", values, name);
                } else {
                    add(known.empty() ? name : std::string(known), values, name);
                }
            }

            void add_picture(uint32_t type, const std::string &mime, const std::string &description, Bytes data) {
                if (data.empty() || mime == kLinkMime) {
                    leave_out("link to a picture");
                    return;
                }
                PictureFacts const facts = look_at_picture(data, mime);
                std::vector<uint8_t> block;
                auto const push_text = [&block](const std::string &text) {
                    push_be32(block, static_cast<uint32_t>(text.size()));
                    block.insert(block.end(), text.begin(), text.end());
                };
                push_be32(block, type <= 20u ? type : kOtherPicture);
                push_text(facts.mime);
                push_text(description);
                push_be32(block, facts.width);
                push_be32(block, facts.height);
                push_be32(block, facts.depth);
                push_be32(block, 0u); // colors of a palette: not known
                push_be32(block, static_cast<uint32_t>(data.size()));
                block.insert(block.end(), data.begin(), data.end());
                if (!store_flac_picture(out_.tags, block)) out_.dropped_picture_sizes.push_back(data.size());
            }

            // A FLAC picture block in base64, as Ogg files have it
            void add_picture_block(const std::string &base64) {
                std::vector<uint8_t> block;
                FlacPicture picture;
                if (!base64_decode(base64, block) || !parse_flac_picture_block(block, picture)) {
                    leave_out("METADATA_BLOCK_PICTURE");
                } else if (!store_flac_picture(out_.tags, block)) {
                    out_.dropped_picture_sizes.push_back(picture.data.size());
                }
            }

            void leave_out(const std::string &what) { ++out_.fields_left_out[what]; }

            ForeignTags take() { return std::move(out_); }

          private:
            bool add_value(const std::string &key, const std::string &value) {
                if (key.empty() || key.find('=') != std::string::npos || key.find('\0') != std::string::npos ||
                    !is_valid_utf8(key)) {
                    return false;
                }
                std::string const lower = to_lower_ascii(key);
                if (is_binary_block_tag(lower) || earlier_.contains(lower)) return true; // is there already
                if (fields_ >= kMaxFields || value.size() > kMaxTextBytes - text_bytes_) return false;
                ++fields_;
                text_bytes_ += value.size();
                std::string const text = from_unknown(bytes_of(value));
                auto const [it, is_new] = key_of_.try_emplace(lower, key);
                std::string &stored = out_.tags[it->second];
                if (!is_new) stored.push_back('\0');
                stored += text;
                return true;
            }

            ForeignTags out_;
            std::set<std::string> earlier_;
            std::map<std::string, std::string> key_of_;
            size_t fields_ = 0u;
            size_t text_bytes_ = 0u;
        };

        // --------------------------------------------------------------------------------------------------------
        // ID3v2

        // Text of a frame in the encoding that the first byte of the frame names. A NUL between two values stays.
        std::string id3_text(uint8_t encoding, Bytes data) {
            if (encoding == 0u) return from_latin1(data);
            if (encoding == 3u) return from_unknown(data);
            std::string out;
            bool big_endian = encoding == 2u;
            for (size_t start = 0u; start + 2u <= data.size();) {
                size_t end = start;
                while (end + 2u <= data.size() && (data[end] != 0u || data[end + 1u] != 0u)) end += 2u;
                if (start > 0u) out.push_back('\0');
                Bytes part = data.subspan(start, end - start);
                if (part.size() >= 2u &&
                    ((part[0] == 0xFFu && part[1] == 0xFEu) || (part[0] == 0xFEu && part[1] == 0xFFu))) {
                    big_endian = part[0] == 0xFEu;
                    part = part.subspan(2u);
                }
                out += from_utf16(part, big_endian);
                start = end + 2u;
            }
            return out;
        }

        // Takes a text up to its NUL from the start of `data`.
        std::string take_id3_text(uint8_t encoding, Bytes &data) {
            size_t const unit = (encoding == 1u || encoding == 2u) ? 2u : 1u;
            size_t end = 0u;
            while (end + unit <= data.size() && (data[end] != 0u || data[end + unit - 1u] != 0u)) end += unit;
            std::string out = id3_text(encoding, data.first(std::min(end, data.size())));
            data = data.subspan(std::min(end + unit, data.size()));
            return out;
        }

        std::vector<uint8_t> undo_unsynchronisation(Bytes data) {
            std::vector<uint8_t> out;
            out.reserve(data.size());
            for (size_t i = 0u; i < data.size(); ++i) {
                out.push_back(data[i]);
                if (data[i] == 0xFFu && i + 1u < data.size() && data[i + 1u] == 0u) ++i;
            }
            return out;
        }

        uint32_t synchsafe(const uint8_t *p) noexcept {
            return (static_cast<uint32_t>(p[0] & 0x7Fu) << 21) | (static_cast<uint32_t>(p[1] & 0x7Fu) << 14) |
                   (static_cast<uint32_t>(p[2] & 0x7Fu) << 7) | static_cast<uint32_t>(p[3] & 0x7Fu);
        }

        // "17", "(17)", "(17)(18)", "(17)Hard Rock", "((text)"
        std::vector<std::string> genre_names(const std::string &value) {
            auto const by_number = [](std::string_view text) -> std::string {
                if (text == "RX") return "Remix";
                if (text == "CR") return "Cover";
                size_t number = 0u;
                for (char const c : text) {
                    if (c < '0' || c > '9' || number > 1000u) return {};
                    number = number * 10u + static_cast<size_t>(c - '0');
                }
                return !text.empty() && number < std::size(kGenres) ? std::string(kGenres[number]) : std::string();
            };
            std::vector<std::string> out;
            std::string_view rest = value;
            while (rest.size() >= 3u && rest[0] == '(' && rest[1] != '(') {
                size_t const end = rest.find(')');
                std::string name = end == std::string_view::npos ? std::string() : by_number(rest.substr(1u, end - 1u));
                if (name.empty()) break;
                out.push_back(std::move(name));
                rest.remove_prefix(end + 1u);
            }
            if (rest.starts_with("((")) rest.remove_prefix(1u);
            std::string const whole = by_number(rest);
            if (!rest.empty()) out.push_back(whole.empty() ? std::string(rest) : whole);
            if (out.size() == 2u && out[0] == out[1]) out.pop_back(); // "(17)Rock"
            return out;
        }

        void add_id3_people(TagCollector &out, const std::vector<std::string> &values, const std::string &what) {
            for (size_t i = 0u; i + 1u < values.size(); i += 2u) {
                static constexpr NamePair kRoles[] = {{"producer", "PRODUCER"},
                                                      {"engineer", "ENGINEER"},
                                                      {"arranger", "ARRANGER"},
                                                      {"mix", "MIXER"},
                                                      {"dj-mix", "DJMIXER"}};
                std::string_view const role = find_name(kRoles, to_lower_ascii(values[i]));
                if (!role.empty()) {
                    out.add(std::string(role), {values[i + 1u]}, what);
                } else {
                    out.add("PERFORMER", {values[i + 1u] + (values[i].empty() ? "" : " (" + values[i] + ")")}, what);
                }
            }
        }

        struct Id3Date { // ID3v2.3 has the year and the day in two frames
            std::string year;
            std::string day_month;
        };

        void read_id3_frame(TagCollector &out, const std::string &id, Bytes data, bool is_v22, Id3Date &date) {
            if (data.empty()) return;
            uint8_t const encoding = data[0];
            Bytes rest = data.subspan(1u);
            if (encoding > 3u && id != "UFID" && !id.starts_with('W')) {
                out.leave_out(id);
            } else if (id == "TXXX") {
                std::string const name = take_id3_text(encoding, rest);
                // FFmpeg writes lyrics as a field with the name of their frame.
                std::string const key = name == "USLT" ? "LYRICS" : name;
                out.add_named(key.empty() ? id : key, split_values(id3_text(encoding, rest)));
            } else if (id == "TSSE") {
                return; // the encoder and its settings, which are not those of the new file
            } else if (id[0] == 'T' && id != "TIPL" && id != "TMCL") {
                auto values = split_values(id3_text(encoding, rest));
                if (id == "TCON") {
                    for (const auto &value : values) out.add("GENRE", genre_names(value), id);
                } else if (id == "TRCK") {
                    out.add_position("TRACKNUMBER", "TRACKTOTAL", values, id);
                } else if (id == "TPOS") {
                    out.add_position("DISCNUMBER", "DISCTOTAL", values, id);
                } else if (id == "TYER" || id == "TDAT") {
                    if (!values.empty()) (id == "TYER" ? date.year : date.day_month) = values[0];
                } else {
                    std::string_view const known = find_name(kId3Names, id);
                    out.add(known.empty() ? id : std::string(known), values, id);
                }
            } else if (id == "TIPL" || id == "TMCL" || id == "IPLS") {
                add_id3_people(out, split_values(id3_text(encoding, rest)), id);
            } else if ((id == "COMM" || id == "USLT") && rest.size() >= 3u) {
                rest = rest.subspan(3u); // the language
                std::string const about = take_id3_text(encoding, rest);
                std::string key = id == "USLT" ? "LYRICS" : "COMMENT";
                if (id == "COMM" && !about.empty()) key = about.starts_with("iTun") ? about : key + ":" + about;
                out.add(key, split_values(id3_text(encoding, rest)), id);
            } else if (id == "APIC") {
                std::string mime;
                if (is_v22) {
                    mime = from_latin1(rest.first(std::min<size_t>(rest.size(), 3u)));
                    rest = rest.subspan(mime.size() == 3u ? 3u : rest.size());
                } else {
                    mime = take_id3_text(0u, rest);
                }
                if (rest.empty()) {
                    out.leave_out(id);
                    return;
                }
                uint32_t const type = rest[0];
                rest = rest.subspan(1u);
                std::string const description = take_id3_text(encoding, rest);
                out.add_picture(type, mime, description, rest);
            } else if (id == "WXXX") {
                std::string const name = take_id3_text(encoding, rest);
                out.add_named(name.empty() ? id : name, split_values(from_latin1(rest)));
            } else if (id[0] == 'W') {
                out.add(id, split_values(from_latin1(data)), id);
            } else if (id == "UFID" && text_of(data).starts_with(std::string("http://musicbrainz.org") + '\0')) {
                out.add("MUSICBRAINZ_TRACKID", {from_latin1(data.subspan(23u))}, id);
            } else {
                out.leave_out(id);
            }
        }

        bool is_id3_frame_name(Bytes at, size_t length) noexcept {
            if (at.size() < length) return false;
            return std::all_of(at.begin(), at.begin() + static_cast<std::ptrdiff_t>(length),
                               [](uint8_t c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); });
        }

        // The size of a whole tag at the start of `head`, which holds ten bytes; 0 when none starts there.
        uint64_t id3v2_size(Bytes head) noexcept {
            if (head.size() < 10u || std::memcmp(head.data(), "ID3", 3u) != 0 || head[3] < 2u || head[3] > 4u)
                return 0u;
            if (((head[6] | head[7] | head[8] | head[9]) & 0x80u) != 0u) return 0u;
            return 10u + static_cast<uint64_t>(synchsafe(head.data() + 6u)) + ((head[5] & 0x10u) != 0u ? 10u : 0u);
        }

        void read_id3v2(TagCollector &out, Bytes tag) {
            if (id3v2_size(tag) == 0u) return;
            uint8_t const version = tag[3];
            uint8_t const flags = tag[5];
            bool const all_unsync = (flags & 0x80u) != 0u;
            Bytes body = tag.subspan(10u, std::min<size_t>(tag.size() - 10u, synchsafe(tag.data() + 6u)));
            std::vector<uint8_t> plain;
            if (all_unsync && version < 4u) {
                plain = undo_unsynchronisation(body);
                body = plain;
            }
            if (version == 2u && (flags & 0x40u) != 0u) { // a compression that was never defined
                out.leave_out("ID3");
                return;
            }
            if ((flags & 0x40u) != 0u && body.size() >= 4u) {
                uint64_t const extended = version == 4u ? synchsafe(body.data()) : 4ull + rd_be32(body.data());
                body = body.subspan(static_cast<size_t>(std::min<uint64_t>(extended, body.size())));
            }

            size_t const id_length = version == 2u ? 3u : 4u;
            size_t const header_length = version == 2u ? 6u : 10u;
            Id3Date date;
            while (body.size() > header_length && is_id3_frame_name(body, id_length)) {
                std::string id = text_of(body.first(id_length));
                uint32_t size = version == 2u ? rd_be24(body.data() + 3u) : rd_be32(body.data() + 4u);
                if (version == 4u) {
                    // Some programs write a plain number. It is one when a frame begins after it and not after the
                    // other.
                    auto const ends_at_frame = [&](uint64_t n) {
                        if (n > body.size() - header_length) return false;
                        Bytes const after = body.subspan(header_length + static_cast<size_t>(n));
                        return after.empty() || after[0] == 0u || is_id3_frame_name(after, id_length);
                    };
                    uint32_t const safe = synchsafe(body.data() + 4u);
                    if ((size & 0x80808080u) == 0u && (ends_at_frame(safe) || !ends_at_frame(size))) size = safe;
                }
                if (size > body.size() - header_length) {
                    out.leave_out(id);
                    break;
                }
                Bytes data = body.subspan(header_length, size);
                uint8_t const format = version == 2u ? 0u : body[9];
                body = body.subspan(header_length + size);

                bool const is_packed = version == 3u ? (format & 0xC0u) != 0u : (format & 0x0Cu) != 0u;
                bool const has_group = version == 3u ? (format & 0x20u) != 0u : (format & 0x40u) != 0u;
                bool const has_length = version == 4u && (format & 0x01u) != 0u;
                size_t const before_data = (has_group ? 1u : 0u) + (has_length ? 4u : 0u);
                if (is_packed || before_data > data.size()) { // compressed or encrypted
                    out.leave_out(id);
                    continue;
                }
                data = data.subspan(before_data);
                std::vector<uint8_t> unpacked;
                if (version == 4u && (all_unsync || (format & 0x02u) != 0u)) {
                    unpacked = undo_unsynchronisation(data);
                    data = unpacked;
                }
                if (version == 2u) {
                    std::string_view const name = find_name(kId3v22Names, id);
                    if (!name.empty()) id = name;
                }
                read_id3_frame(out, id, data, version == 2u, date);
            }
            if (!date.year.empty()) {
                bool const has_day = date.year.size() == 4u && date.day_month.size() == 4u;
                out.add("DATE",
                        {has_day ? date.year + "-" + date.day_month.substr(2u) + "-" + date.day_month.substr(0u, 2u)
                                 : date.year},
                        "TYER");
            }
        }

        // --------------------------------------------------------------------------------------------------------
        // APEv2

        uint32_t picture_type_of(std::string name) {
            static constexpr std::string_view kTypes[] = {"other",
                                                          "file icon",
                                                          "other file icon",
                                                          "front",
                                                          "back",
                                                          "leaflet page",
                                                          "media",
                                                          "lead artist",
                                                          "artist",
                                                          "conductor",
                                                          "band",
                                                          "composer",
                                                          "lyricist",
                                                          "recording location",
                                                          "during recording",
                                                          "during performance",
                                                          "video",
                                                          "bright",
                                                          "illustration",
                                                          "band logotype",
                                                          "publisher logotype"};
            name = to_lower_ascii(std::move(name));
            for (uint32_t type = 0u; type < std::size(kTypes); ++type) {
                if (name == kTypes[type]) return type;
            }
            static constexpr NamePair kOther[] = {
                {"cover (front)", "3"},
                {"cover (back)", "4"},
                {"icon", "1"},
                {"32x32 pixels 'file icon' (png only)", "1"},
                {"media (e.g. label side of cd)", "6"},
                {"lead artist/lead performer/soloist", "7"},
                {"artist/performer", "8"},
                {"band/orchestra", "10"},
                {"lyricist/text writer", "12"},
                {"movie/video screen capture", "16"},
                {"a bright coloured fish", "17"},
                {"band/artist logotype", "19"},
                {"publisher/studio logotype", "20"},
            };
            std::string const number(find_name(kOther, name));
            return number.empty() ? kOtherPicture : static_cast<uint32_t>(std::stoul(number));
        }

        void read_ape_items(TagCollector &out, Bytes items, uint32_t count) {
            for (uint32_t i = 0u; i < count && items.size() > 8u; ++i) {
                uint32_t const size = rd_le32(items.data());
                uint32_t const kind = (rd_le32(items.data() + 4u) >> 1) & 3u;
                items = items.subspan(8u);
                auto const nul = std::find(items.begin(), items.end(), static_cast<uint8_t>(0u));
                if (nul == items.end()) return;
                std::string const key = text_of(items.first(static_cast<size_t>(nul - items.begin())));
                items = items.subspan(static_cast<size_t>(nul - items.begin()) + 1u);
                if (size > items.size()) {
                    out.leave_out(key);
                    return;
                }
                Bytes data = items.first(size);
                items = items.subspan(size);
                std::string const lower = to_lower_ascii(key);
                if (kind == 0u || kind == 2u) { // text, or a link
                    out.add_named(key, split_values(from_unknown(data)));
                } else if (kind == 1u && lower.starts_with("cover art")) {
                    auto const name_end = std::find(data.begin(), data.end(), static_cast<uint8_t>(0u));
                    if (name_end == data.end()) {
                        out.leave_out(key);
                        continue;
                    }
                    size_t const open = lower.find('(');
                    std::string const type =
                        open == std::string::npos ? "front" : lower.substr(open + 1u, lower.find(')') - open - 1u);
                    data = data.subspan(static_cast<size_t>(name_end - data.begin()) + 1u);
                    out.add_picture(picture_type_of(type), "", "", data);
                } else {
                    out.leave_out(key);
                }
            }
        }

        // A file or bytes in memory
        class Source {
          public:
            explicit Source(std::istream &is) : is_(is) {
                is_.clear();
                is_.seekg(0, std::ios::end);
                auto const end = is_.tellg();
                size_ = is_ && end > 0 ? static_cast<uint64_t>(end) : 0u;
            }

            uint64_t size() const noexcept { return size_; }

            bool has(uint64_t pos, uint64_t n) const noexcept { return pos <= size_ && n <= size_ - pos; }

            // False when the file does not hold these bytes.
            bool read(uint64_t pos, void *to, size_t n) {
                if (!has(pos, n)) return false;
                is_.clear();
                is_.seekg(static_cast<std::streamoff>(pos));
                is_.read(static_cast<char *>(to), static_cast<std::streamsize>(n));
                return is_.good();
            }

            // Empty when the file does not hold them, or when they are more than a tag may have.
            std::vector<uint8_t> read(uint64_t pos, uint64_t n) {
                std::vector<uint8_t> out;
                if (n == 0u || n > kMaxTagBytes || !has(pos, n)) return out;
                out.resize(static_cast<size_t>(n));
                if (!read(pos, out.data(), out.size())) out.clear();
                return out;
            }

          private:
            std::istream &is_;
            uint64_t size_ = 0u;
        };

        // Reads what `size` bytes at `pos` hold with `reader`, or says that they are too many.
        template <typename Reader>
        void read_part(TagCollector &out, Source &file, uint64_t pos, uint64_t size, const std::string &what,
                       Reader &&reader) {
            if (size == 0u) return;
            auto const bytes = file.read(pos, size);
            if (bytes.empty()) {
                out.leave_out(what);
            } else {
                reader(Bytes(bytes));
            }
        }

        // An APEv1 or APEv2 tag at the end, which an ID3v1 tag may follow.
        void read_ape_tag(TagCollector &out, Source &file) {
            uint8_t footer[32]{};
            uint64_t end = file.size();
            char id3v1[3]{};
            if (end >= 128u && file.read(end - 128u, id3v1, 3u) && std::memcmp(id3v1, "TAG", 3u) == 0) end -= 128u;
            if (end < 32u || !file.read(end - 32u, footer, 32u) || std::memcmp(footer, "APETAGEX", 8u) != 0) return;
            uint32_t const size = rd_le32(footer + 12u); // of the items and this footer
            if (size < 32u || size > end) return;
            read_part(out, file, end - size, size - 32u, "APE",
                      [&](Bytes items) { read_ape_items(out, items, rd_le32(footer + 16u)); });
        }

        // -------------------------------------------------------------------------------------------- RIFF, AIFF and
        // CAF

        void read_info_list(TagCollector &out, Bytes list) {
            while (list.size() >= 8u) {
                std::string const id = text_of(list.first(4u));
                uint32_t const size = rd_le32(list.data() + 4u);
                list = list.subspan(8u);
                Bytes data = list.first(std::min<size_t>(size, list.size()));
                list = list.subspan(std::min<size_t>(static_cast<size_t>(size) + (size & 1u), list.size()));
                data = data.first(
                    static_cast<size_t>(std::find(data.begin(), data.end(), static_cast<uint8_t>(0u)) - data.begin()));
                if (id == "ISFT") continue; // the program that wrote the file
                std::string_view const known = find_name(kInfoNames, id);
                std::vector<std::string> const value = {from_unknown(data)};
                if (known == "TRACKNUMBER") {
                    out.add_position("TRACKNUMBER", "TRACKTOTAL", value, id);
                } else {
                    out.add(known.empty() ? id : std::string(known), value, id);
                }
            }
        }

        struct Chunk {
            std::string id;
            uint64_t pos = 0u;
            uint64_t size = 0u;
        };

        // The chunks of a RIFF, RF64 or AIFF file. A size that is too large ends at the end of the file.
        std::vector<Chunk> list_chunks(Source &file, bool big_endian) {
            std::vector<Chunk> out;
            uint64_t data_size = 0u; // RF64 keeps it in the first chunk
            uint8_t head[8]{};
            for (uint64_t pos = 12u; out.size() < kMaxBoxes && file.read(pos, head, 8u);) {
                Chunk chunk;
                chunk.id = text_of(Bytes(head, 4u));
                chunk.pos = pos + 8u;
                chunk.size = big_endian ? rd_be32(head + 4u) : rd_le32(head + 4u);
                uint8_t sizes[16]{};
                if (chunk.id == "ds64" && file.read(chunk.pos, sizes, 16u)) data_size = rd_le64(sizes + 8u);
                if (chunk.id == "data" && chunk.size == 0xFFFFFFFFu && data_size > 0u) chunk.size = data_size;
                chunk.size = std::min(chunk.size, file.size() - chunk.pos);
                pos = chunk.pos + chunk.size + (chunk.size & 1u);
                out.push_back(std::move(chunk));
            }
            return out;
        }

        void read_riff_tags(TagCollector &out, Source &file) {
            auto const chunks = list_chunks(file, false);
            for (const auto &chunk : chunks) {
                if (to_lower_ascii(chunk.id) == "id3 ") {
                    read_part(out, file, chunk.pos, chunk.size, "ID3", [&out](Bytes tag) { read_id3v2(out, tag); });
                }
            }
            out.next_source();
            for (const auto &chunk : chunks) {
                char type[4]{};
                if (chunk.id == "LIST" && chunk.size >= 4u && file.read(chunk.pos, type, 4u) &&
                    std::memcmp(type, "INFO", 4u) == 0) {
                    read_part(out, file, chunk.pos + 4u, chunk.size - 4u, "LIST INFO",
                              [&out](Bytes list) { read_info_list(out, list); });
                }
            }
        }

        void read_aiff_tags(TagCollector &out, Source &file) {
            auto const chunks = list_chunks(file, true);
            for (const auto &chunk : chunks) {
                if (to_lower_ascii(chunk.id) == "id3 ") {
                    read_part(out, file, chunk.pos, chunk.size, "ID3", [&out](Bytes tag) { read_id3v2(out, tag); });
                }
            }
            out.next_source();
            for (const auto &chunk : chunks) {
                std::string_view const key = find_name(kAiffNames, chunk.id);
                if (key.empty()) continue;
                read_part(out, file, chunk.pos, chunk.size, chunk.id,
                          [&](Bytes text) { out.add(std::string(key), split_values(from_unknown(text)), chunk.id); });
            }
        }

        void read_caf_tags(TagCollector &out, Source &file) {
            uint8_t head[12]{};
            size_t seen = 0u;
            for (uint64_t pos = 8u; seen < kMaxBoxes && file.read(pos, head, 12u); ++seen) {
                uint64_t const size = rd_be64(head + 4u);
                pos += 12u;
                if (std::memcmp(head, "info", 4u) == 0) {
                    read_part(out, file, pos, size, "info", [&out](Bytes info) {
                        if (info.size() < 4u) return;
                        auto const words = split_values(from_unknown(info.subspan(4u)));
                        for (size_t i = 0u; i + 1u < words.size(); i += 2u) out.add_named(words[i], {words[i + 1u]});
                    });
                }
                if (size > file.size() - pos) break; // audio of unknown size is the last chunk
                pos += size;
            }
        }

        // ----------------------------------------------------------------------------------------------------------
        // Ogg

        void read_vorbis_comments(TagCollector &out, Bytes data) {
            takx::ByteReader r(data);
            if (!r.has(4u)) return;
            uint32_t const vendor = r.read_u32_le("");
            if (!r.has(vendor)) return;
            r.skip(vendor, "");
            if (!r.has(4u)) return;
            uint32_t const count = r.read_u32_le("");
            for (uint32_t i = 0u; i < count && r.has(4u); ++i) {
                uint32_t const size = r.read_u32_le("");
                if (!r.has(size)) {
                    out.leave_out("a comment that is cut off");
                    return;
                }
                std::string const text = r.read_string(size, "");
                size_t const eq = text.find('=');
                if (eq == std::string::npos) continue;
                std::string const key = text.substr(0u, eq);
                std::string const lower = to_lower_ascii(key);
                if (lower == "metadata_block_picture") {
                    out.add_picture_block(text.substr(eq + 1u));
                } else if (lower != "encoder") {
                    std::string_view const known = find_name(kNames, lower);
                    out.add(to_lower_ascii(std::string(known)) == lower ? std::string(known) : key,
                            {text.substr(eq + 1u)}, key);
                }
            }
        }

        // The first packets of the first stream with audio, until `take` says that it has enough.
        void read_ogg_packets(Source &file, const std::function<bool(Bytes)> &take) {
            static constexpr std::string_view kStarts[] = {"\x01vorbis", "OpusHead",
                                                           "\x7F"
                                                           "FLAC",
                                                           "Speex   "};
            bool found = false;
            uint32_t serial = 0u;
            std::vector<uint8_t> packet;
            uint8_t head[27]{};
            uint64_t pos = 0u;
            for (size_t pages = 0u; pages < kMaxBoxes && file.read(pos, head, 27u); ++pages) {
                uint8_t lacing[255]{};
                size_t const segments = head[26];
                if (std::memcmp(head, "OggS", 4u) != 0 || !file.read(pos + 27u, lacing, segments)) return;
                size_t body_size = 0u;
                for (size_t i = 0u; i < segments; ++i) body_size += lacing[i];
                std::vector<uint8_t> const body = file.read(pos + 27u + segments, body_size);
                if (body.size() != body_size) return;
                pos += 27u + segments + body_size;
                uint32_t const page_serial = rd_le32(head + 14u);
                if (!found) {
                    std::string_view const start(reinterpret_cast<const char *>(body.data()), body.size());
                    found = std::any_of(std::begin(kStarts), std::end(kStarts),
                                        [&start](std::string_view name) { return start.starts_with(name); });
                    serial = page_serial;
                }
                if (!found || page_serial != serial) continue;
                size_t at = 0u;
                for (size_t i = 0u; i < segments; ++i) {
                    if (packet.size() + lacing[i] > kMaxTagBytes) return;
                    packet.insert(packet.end(), body.begin() + static_cast<std::ptrdiff_t>(at),
                                  body.begin() + static_cast<std::ptrdiff_t>(at + lacing[i]));
                    at += lacing[i];
                    if (lacing[i] < 255u) {
                        if (!take(packet)) return;
                        packet.clear();
                    }
                }
            }
        }

        void read_ogg_tags(TagCollector &out, Source &file) {
            size_t number = 0u;
            bool is_flac = false;
            read_ogg_packets(file, [&](Bytes packet) {
                if (number++ == 0u) {
                    is_flac = !packet.empty() && packet[0] == 0x7Fu;
                    return true;
                }
                if (is_flac) { // each packet is a metadata block
                    if (packet.size() < 4u || packet[0] == 0xFFu) return false;
                    Bytes const block = packet.subspan(4u);
                    if ((packet[0] & 0x7Fu) == 4u) read_vorbis_comments(out, block);
                    if (FlacPicture p; (packet[0] & 0x7Fu) == 6u && parse_flac_picture_block(block, p)) {
                        out.add_picture(p.type, std::string(p.mime_type), std::string(p.description), p.data);
                    }
                    return (packet[0] & 0x80u) == 0u;
                }
                std::string const text = text_of(packet.first(std::min<size_t>(packet.size(), 8u)));
                size_t const skip = text == "OpusTags" ? 8u : text.starts_with("\x03vorbis") ? 7u : 0u;
                read_vorbis_comments(out, packet.subspan(skip));
                return false;
            });
        }

        // ----------------------------------------------------------------------------------------------------------
        // MP4

        struct Box {
            std::string type;
            uint64_t pos = 0u; // of the content
            uint64_t size = 0u;
        };

        std::vector<Box> list_boxes(Source &file, uint64_t pos, uint64_t size) {
            std::vector<Box> out;
            uint64_t const end = pos + std::min(size, file.size() - std::min(pos, file.size()));
            uint8_t head[16]{};
            while (out.size() < kMaxBoxes && pos + 8u <= end && file.read(pos, head, 8u)) {
                uint64_t box_size = rd_be32(head);
                uint64_t head_size = 8u;
                if (box_size == 1u) {
                    if (pos + 16u > end || !file.read(pos, head, 16u)) break;
                    box_size = rd_be64(head + 8u);
                    head_size = 16u;
                } else if (box_size == 0u) {
                    box_size = end - pos;
                }
                if (box_size < head_size || box_size > end - pos) break;
                out.push_back({text_of(Bytes(head + 4u, 4u)), pos + head_size, box_size - head_size});
                pos += box_size;
            }
            return out;
        }

        // The name of an item as text: its first letter may be the sign (c) in Latin-1.
        std::string mp4_item_name(const std::string &type) {
            return from_unknown(bytes_of(type));
        }

        void read_mp4_item(TagCollector &out, Source &file, const Box &item) {
            std::string name; // of a free item, which has the type "----"
            std::vector<std::string> values;
            std::string const what = mp4_item_name(item.type);
            for (const auto &box : list_boxes(file, item.pos, item.size)) {
                if (box.type == "name" && box.size > 4u) {
                    auto const text = file.read(box.pos + 4u, box.size - 4u);
                    name = from_unknown(text);
                }
                if (box.type != "data" || box.size < 8u) continue;
                uint8_t head[4]{};
                if (!file.read(box.pos, head, 4u)) return;
                uint32_t const kind = rd_be32(head) & 0xFFFFFFu;
                auto const data = file.read(box.pos + 8u, box.size - 8u);
                if (data.empty()) {
                    if (box.size > 8u) out.leave_out(what);
                    continue;
                }
                if (item.type == "covr") {
                    out.add_picture(kFrontCover, kind == 13u ? "image/jpeg" : kind == 14u ? "image/png" : "", "", data);
                } else if (item.type == "trkn" || item.type == "disk") {
                    if (data.size() < 6u) continue;
                    bool const is_track = item.type == "trkn";
                    uint32_t const number = rd_be16(data.data() + 2u);
                    uint32_t const total = rd_be16(data.data() + 4u);
                    if (number > 0u) out.add(is_track ? "TRACKNUMBER" : "DISCNUMBER", {std::to_string(number)}, what);
                    if (total > 0u) out.add(is_track ? "TRACKTOTAL" : "DISCTOTAL", {std::to_string(total)}, what);
                } else if (item.type == "gnre") {
                    uint32_t const number = data.size() >= 2u ? rd_be16(data.data()) : 0u;
                    if (number > 0u) out.add("GENRE", genre_names(std::to_string(number - 1u)), what);
                } else if (kind == 1u) {
                    values.push_back(from_unknown(data));
                } else if (kind == 21u || kind == 22u || (kind == 0u && !find_name(kMp4Names, item.type).empty())) {
                    if (data.size() > 8u) {
                        out.leave_out(what);
                        continue;
                    }
                    uint64_t number = 0u;
                    for (uint8_t const byte : data) number = (number << 8) | byte;
                    values.push_back(std::to_string(number));
                } else {
                    out.leave_out(item.type == "----" && !name.empty() ? name : what);
                }
            }
            if (values.empty() || item.type == "\xA9too") return; // the encoder
            if (item.type == "----") {
                out.add_named(name.empty() ? what : name, values);
            } else {
                std::string_view const known = find_name(kMp4Names, item.type);
                if (known == "COMPILATION" && values == std::vector<std::string>{"0"}) return;
                out.add(known.empty() ? what : std::string(known), values, what);
            }
        }

        void read_mp4_tags(TagCollector &out, Source &file) {
            std::vector<Box> level = {{"", 0u, file.size()}};
            for (std::string_view const wanted : {"moov", "udta", "meta", "ilst"}) {
                std::vector<Box> next;
                for (const auto &parent : level) {
                    // `meta` has a version before its content, except in QuickTime files.
                    uint8_t head[8]{};
                    bool const has_version = parent.type == "meta" && file.read(parent.pos, head, 8u) &&
                                             std::memcmp(head + 4u, "hdlr", 4u) != 0;
                    uint64_t const skip = std::min<uint64_t>(has_version ? 4u : 0u, parent.size);
                    for (auto &box : list_boxes(file, parent.pos + skip, parent.size - skip)) {
                        if (box.type == wanted) next.push_back(std::move(box));
                    }
                }
                level = std::move(next);
            }
            for (const auto &list : level) {
                for (const auto &item : list_boxes(file, list.pos, list.size)) read_mp4_item(out, file, item);
            }
        }

        // ---------------------------------------------------------------------------------------------------------
        // JSON

        class JsonParser {
          public:
            explicit JsonParser(std::string_view text) : text_(text) {}

            Json parse() {
                Json out = value(0);
                skip_blanks();
                if (pos_ != text_.size()) fail();
                return out;
            }

          private:
            [[noreturn]] static void fail() { throw std::runtime_error("invalid JSON"); }

            void skip_blanks() {
                while (pos_ < text_.size() && std::strchr(" \t\r\n", text_[pos_]) != nullptr && text_[pos_] != '\0')
                    ++pos_;
            }

            char peek() {
                skip_blanks();
                if (pos_ >= text_.size()) fail();
                return text_[pos_];
            }

            void expect(char c) {
                if (peek() != c) fail();
                ++pos_;
            }

            uint32_t hex4() {
                if (text_.size() - pos_ < 4u) fail();
                uint32_t out = 0u;
                for (int i = 0; i < 4; ++i) {
                    char const c = text_[pos_++];
                    uint32_t const digit = (c >= '0' && c <= '9')   ? static_cast<uint32_t>(c - '0')
                                           : (c >= 'a' && c <= 'f') ? static_cast<uint32_t>(c - 'a') + 10u
                                           : (c >= 'A' && c <= 'F') ? static_cast<uint32_t>(c - 'A') + 10u
                                                                    : 16u;
                    if (digit > 15u) fail();
                    out = (out << 4) | digit;
                }
                return out;
            }

            std::string string() {
                expect('"');
                std::string out;
                while (true) {
                    if (pos_ >= text_.size()) fail();
                    char const c = text_[pos_++];
                    if (c == '"') return out;
                    if (c != '\\') {
                        out.push_back(c);
                        continue;
                    }
                    if (pos_ >= text_.size()) fail();
                    char const escape = text_[pos_++];
                    static constexpr std::string_view kFrom = "\"\\/bfnrt";
                    static constexpr std::string_view kTo = "\"\\/\b\f\n\r\t";
                    if (size_t const i = kFrom.find(escape); i != std::string_view::npos) {
                        out.push_back(kTo[i]);
                    } else if (escape == 'u') {
                        uint32_t code = hex4();
                        if (code >= 0xD800u && code < 0xDC00u && text_.substr(pos_, 2u) == "\\u") {
                            pos_ += 2u;
                            uint32_t const low = hex4();
                            code = (low & 0xFC00u) == 0xDC00u ? 0x10000u + ((code - 0xD800u) << 10) + (low - 0xDC00u)
                                                              : 0xFFFDu;
                        }
                        append_utf8(out, code);
                    } else {
                        fail();
                    }
                }
            }

            Json value(int depth) {
                if (depth > 32) fail();
                Json out;
                char const first = peek();
                if (first == '{' || first == '[') {
                    char const last = first == '{' ? '}' : ']';
                    ++pos_;
                    for (bool more = peek() != last; more;) {
                        std::string name;
                        if (first == '{') {
                            peek();
                            name = string();
                            expect(':');
                        }
                        out.items.push_back(value(depth + 1));
                        out.items.back().name = std::move(name);
                        more = peek() == ',';
                        if (more) ++pos_;
                    }
                    expect(last);
                } else if (first == '"') {
                    out.text = string();
                } else {
                    size_t const start = pos_;
                    while (pos_ < text_.size() && (std::isalnum(static_cast<unsigned char>(text_[pos_])) != 0 ||
                                                   text_[pos_] == '-' || text_[pos_] == '+' || text_[pos_] == '.')) {
                        ++pos_;
                    }
                    if (pos_ == start) fail();
                    out.text = text_.substr(start, pos_ - start);
                }
                return out;
            }

            std::string_view text_;
            size_t pos_ = 0u;
        };
    } // namespace

    const Json &Json::at(std::string_view key) const {
        static const Json kNone;
        for (const auto &item : items) {
            if (item.name == key) return item;
        }
        return kNone;
    }

    Json parse_json(std::string_view text) {
        return JsonParser(text).parse();
    }

    ForeignTags read_foreign_tags(std::istream &is) {
        TagCollector out;
        Source file(is);
        uint8_t head[28]{};
        (void)file.read(0u, head, static_cast<size_t>(std::min<uint64_t>(file.size(), sizeof(head))));
        auto const has = [&head](size_t at, std::string_view text) {
            return std::memcmp(head + at, text.data(), text.size()) == 0;
        };
        if ((has(0u, "RIFF") || has(0u, "RF64")) && has(8u, "WAVE")) {
            read_riff_tags(out, file);
        } else if (has(0u, "FORM") && (has(8u, "AIFF") || has(8u, "AIFC"))) {
            read_aiff_tags(out, file);
        } else if (has(0u, "caff")) {
            read_caf_tags(out, file);
        } else if (has(0u, "OggS")) {
            read_ogg_tags(out, file);
        } else if (has(4u, "ftyp")) {
            read_mp4_tags(out, file);
        } else {
            uint64_t id3_at = has(0u, "DSD ") ? rd_le64(head + 20u) : 0u;
            // One tag, or several after another
            uint8_t id3[10]{};
            for (size_t n = 0u; n < kMaxBoxes && file.read(id3_at, id3, 10u) && id3v2_size(id3) > 0u; ++n) {
                uint64_t const size = std::min(id3v2_size(id3), file.size() - id3_at);
                read_part(out, file, id3_at, size, "ID3", [&out](Bytes tag) { read_id3v2(out, tag); });
                out.next_source();
                id3_at += size;
            }
            read_ape_tag(out, file);
        }
        return out.take();
    }

    ForeignTags tags_from_ffprobe(const Json &probe,
                                  const std::function<std::vector<uint8_t>(const std::string &)> &read_picture) {
        TagCollector out;
        auto const add_all = [&out](const Json &tags) {
            for (const auto &tag : tags.items) {
                std::string const lower = to_lower_ascii(tag.name);
                if (lower == "encoder" || lower == "major_brand" || lower == "minor_version" ||
                    lower == "compatible_brands") {
                    continue; // about the file, not the music
                }
                out.add_named(tag.name, {tag.text});
            }
        };
        add_all(probe.at("format").at("tags"));
        out.next_source();
        for (const auto &stream : probe.at("streams").items) {
            if (stream.at("codec_type").text != "audio") continue;
            add_all(stream.at("tags"));
            break;
        }
        for (const auto &stream : probe.at("streams").items) {
            if (stream.at("disposition").at("attached_pic").text != "1") continue;
            Json const &about = stream.at("tags");
            out.add_picture(picture_type_of(about.at("comment").text), "", about.at("title").text,
                            read_picture(stream.at("index").text));
        }
        return out.take();
    }

    void take_foreign_tags(ForeignTags &&found, const std::string &input_path, const TranscodeOptions &opts,
                           std::map<std::string, std::string> &out) {
        out = std::move(found.tags);
        size_t fields = 0u;
        size_t named = 0u;
        std::string names;
        for (const auto &[name, count] : found.fields_left_out) {
            fields += count;
            if (++named > 20u) continue;
            std::string shown = from_unknown(bytes_of(name)); // the file can hold anything as a name
            for (char &c : shown) {
                if (static_cast<uint8_t>(c) < 0x20u || c == 0x7F) c = '?';
            }
            size_t end = std::min<size_t>(shown.size(), 60u);
            while (end < shown.size() && end > 0u && (static_cast<uint8_t>(shown[end]) & 0xC0u) == 0x80u) --end;
            if (end < shown.size()) shown = shown.substr(0u, end) + "...";
            names += (names.empty() ? "" : ", ") + shown + (count > 1u ? " (" + std::to_string(count) + ")" : "");
        }
        if (named > 20u) names += ", and " + std::to_string(named - 20u) + " other(s)";
        std::string text;
        if (fields > 0u) text = std::to_string(fields) + " tag field(s) (" + names + ")";
        if (!found.dropped_picture_sizes.empty()) {
            text +=
                (text.empty() ? "" : " and ") + std::to_string(found.dropped_picture_sizes.size()) + " picture(s) (";
            for (size_t i = 0u; i < found.dropped_picture_sizes.size(); ++i) {
                text += (i > 0u ? ", " : "") + std::to_string(found.dropped_picture_sizes[i]) + " bytes";
            }
            text += "; the pictures of one file may take up 12 MiB together)";
        }
        if (!text.empty()) emit_warning(opts, "Warning: '" + input_path + "': " + text + " not stored.");
    }

} // namespace takio::detail
