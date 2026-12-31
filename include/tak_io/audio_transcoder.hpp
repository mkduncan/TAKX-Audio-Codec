// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAK_IO_AUDIO_TRANSCODER_HPP
#define TAK_IO_AUDIO_TRANSCODER_HPP

#include <atomic>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace takio {

    enum class AudioFormat : uint8_t {
        Unknown = 0,
        Wav,        // RIFF WAVE (.wav)
        Rf64,       // EBU RF64 (.rf64)
        Wave64,     // Sony Wave64 (.w64)
        Aiff,       // Apple AIFF / AIFF-C (.aif, .aiff, .aifc)
        Caf,        // Apple Core Audio Format (.caf)
        Au,         // Sun / NeXT AU (.au, .snd)
        Raw,        // Headerless PCM / Float (.raw, .pcm)
        Flac,       // Free Lossless Audio Codec (.flac)
        WavPack,    // WavPack lossless/float (.wv)
        Alac,       // Apple Lossless raw/CAF/MP4 (.alac)
        M4a,        // MP4 Audio container: ALAC lossless or AAC lossy (.m4a, .mp4)
        Ape,        // Monkey's Audio lossless (.ape)
        Tta,        // True Audio lossless (.tta)
        Qoa,        // Quite OK Audio fast LMS lossy (.qoa)
        Mp3,        // MPEG-1/2 Audio Layer III (.mp3)
        Opus,       // Opus interactive/music lossy (.opus)
        Vorbis,     // Ogg Vorbis lossy (.ogg, .oga)
        Aac,        // Advanced Audio Coding ADTS (.aac)
        Ac3,        // Dolby Digital AC-3 (.ac3)
        Eac3,       // Dolby Digital Plus E-AC-3 (.eac3)
        Mp2,        // MPEG-1/2 Audio Layer II (.mp2)
        Wma,        // Windows Media Audio (.wma)
        Ulaw,       // Raw ITU-T G.711 mu-law (.ulaw, .ul)
        Alaw,       // Raw ITU-T G.711 A-law (.alaw, .al)
        Tak,        // Original TAK 2.3.3 (.tak)
        Takx,       // TAK-X lossless/hybrid codec (.takx)
        OtherFFmpeg // Other FFmpeg-supported formats (.shn, .mlp, .thd, .mpc, .amr, .webm, .mka, .dsf, .dff)
    };

    enum class BackendPref : uint8_t { Auto = 0, Native = 1, FFmpeg = 2 };

    struct RawAudioSpec {
        bool valid = false;
        uint32_t sample_rate = 44100;
        uint16_t channels = 2;
        uint16_t bits_per_sample = 16;
        bool is_float = false;
        bool is_unsigned = false;
        bool big_endian = false;
        bool is_ulaw = false;
        bool is_alaw = false;
    };

    struct TranscodeOptions {
        std::string in_format_hint;
        std::string out_format_hint;
        std::string out_codec;
        std::string bitrate;
        int vbr_quality = -1;
        int preset = 2;
        int target_pcm_bits = 0;
        BackendPref backend = BackendPref::Auto;
        RawAudioSpec raw_spec{};
        bool copy_tags = true;
        bool target_is_tak233 = false;
        bool target_is_lossy_tak = false;
        bool verify_output = false; // built-in .flac and .wav writers: decode the file and compare the audio
        std::vector<std::string> *warnings = nullptr;
        const std::atomic<bool> *cancel = nullptr; // built-in .flac writer: throws soon after this becomes true
        std::function<void(double)> progress;      // the same: gets the share of the audio that is encoded
        std::string *output_md5_out = nullptr;     // populated with whole-file hex MD5 when verify_output reads it back
    };

    // Thrown for a file that only FFmpeg reads when FFmpeg is not installed. It says nothing about the file.
    struct FfmpegMissing : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    struct TempWavGuard {
        std::string path;
        TempWavGuard() = default;
        TempWavGuard(const TempWavGuard &) = delete;
        TempWavGuard &operator=(const TempWavGuard &) = delete;
        ~TempWavGuard() noexcept;
    };

    bool parse_raw_spec(const std::string &spec, RawAudioSpec &out, std::string &err);
    AudioFormat parse_format_name(const std::string &name);
    AudioFormat detect_format_from_path(const std::string &path);
    AudioFormat detect_format_from_magic(const uint8_t *bytes, size_t len);
    std::string default_extension_for_format(AudioFormat fmt);
    std::string format_display_name(AudioFormat fmt);
    bool is_lossy_format(AudioFormat fmt, const std::string &out_codec = {});
    bool is_standard_uncompressed_wav_file(const std::string &path);
    std::string make_unique_temp_path(const std::string &suffix);
    void print_supported_formats(std::ostream &os);
    int print_foreign_file_info(const std::string &input_path, AudioFormat in_fmt, std::ostream &os);

    // Error handling, disk state, thread safety & ABI policy for takio:
    //   - decode_foreign_to_wav() and encode_wav_to_foreign() throw
    //     std::runtime_error on malformed inputs, unsupported formats, missing
    //     FFmpeg, or I/O errors.
    //   - On throw, encode_wav_to_foreign() removes its temporary sibling file
    //     and leaves any pre-existing destination file untouched (except when
    //     writing directly to stdout '-'); TempWavGuard deletes its temp WAV in
    //     its destructor.
    //   - All functions in namespace takio are stateless and safe to invoke
    //     concurrently from independent threads on distinct paths/streams.
    //   - Foreign containers are buffered in memory during native transcode;
    //     no cross-release binary ABI stability is guaranteed for this static library.

    struct AudioStreamHeader {
        bool valid = false;
        uint32_t sample_rate = 0;
        uint16_t channels = 0;
        uint16_t bits_per_sample = 0;
        bool is_float = false;
        uint64_t frames = 0;     // with audio_md5 only, and in WavDifference
        std::string audio_md5;   // of all samples, as the header stores it; empty when it stores none
        bool md5_as_wav = false; // audio_md5 is that of the samples as a .wav file holds them, as in WavSamples
    };

    // Verifies a FLAC file through the built-in RFC 9639 reader (frame CRCs and STREAMINFO MD5).
    // Throws std::runtime_error on I/O error, checksum failure, malformed stream, or cancellation.
    void verify_flac_file(const std::string &input_path, const std::atomic<bool> *cancel = nullptr);

    // The samples of an uncompressed WAV file, without its header and other chunks. Throws std::runtime_error when it
    // cannot be read.
    struct WavSamples {
        AudioStreamHeader format;
        uint64_t frames = 0;
        std::string md5;
    };
    WavSamples read_wav_samples(const std::string &input_path);

    // Decodes a .flac file with the built-in reader, and gives its samples as if they were in a .wav file, and its tags
    // as decode_foreign_to_wav() does. Throws when anything in it is damaged that the reader can notice.
    WavSamples read_flac_samples(const std::string &input_path, const TranscodeOptions &opts,
                                 std::map<std::string, std::string> &extracted_tags_out);

    // Writes a copy of a .flac file that this library wrote, with `tags` instead of its own; the audio is copied as it
    // is. Throws std::runtime_error on an I/O error, or when the tags do not fit.
    void write_flac_with_tags(const std::string &input_path, const std::string &output_path,
                              const std::map<std::string, std::string> &tags);

    struct WavEncoding {
        uint16_t bits = 0;
        bool is_float = false;
        bool operator==(const WavEncoding &) const = default;
    };

    // Where the samples of two uncompressed WAV files differ, as far as both go. Reads both side by side, so that
    // neither is in memory. With `a_is`, the samples of A are in that encoding and have B's channels, whatever A's
    // header says, and get the integer format of B first, as with --pcm-bits.
    // With `a_to_end`, the length in A's header does not count when B was made with -ihs.
    // Stops when the differences spread over `most` bytes, if that is not 0.
    // Throws std::runtime_error when one cannot be read, or soon after `cancel` becomes true.
    struct WavDifference {
        AudioStreamHeader a;
        AudioStreamHeader b;
        uint64_t frames = 0; // that differ
        uint64_t first = 0;  // of them
        uint64_t last = 0;
        uint64_t same = 0;       // With `a_is`: frames that do not differ, but are not as the one before them
        uint64_t spread = 0;     // Bytes of A from the first to the last of them
        bool a_goes_on = false;  // B has the samples up to the end of file A, and not as many as A's header gives
        bool a_is_short = false; // A's header gives more audio than the file has. No conversion takes it without -ihs
        bool a_misfits = false;  // A's header gives another size of a sample than its format has
    };
    WavDifference compare_wav_samples(const std::string &path_a, const std::string &path_b,
                                      const std::atomic<bool> *cancel = nullptr, const WavEncoding *a_is = nullptr,
                                      bool a_to_end = false, uint64_t most = 0);

    // Whether an AIFF file has as many bytes of audio as its header says: samples, channels, and width. True when it is
    // compressed, too.
    bool aiff_header_fits_audio(const std::string &path);

    // Reads basic stream parameters from the header of a natively supported audio container without decoding audio.
    // Returns false if the format is not natively inspectable or the header cannot be read.
    bool probe_native_header(const std::string &input_path, AudioFormat fmt, AudioStreamHeader &out);

    // Converts any foreign lossless/lossy input file (or stdin '-') into a canonical
    // RIFF/RF64 WAV file suitable for TAK 2.3.3 or TAK-X encoding, and extracts tags.
    // Throws std::runtime_error on invalid input, unsupported codec, or I/O error.
    void decode_foreign_to_wav(const std::string &input_path, const TranscodeOptions &opts, TempWavGuard &temp_wav_out,
                               std::string &effective_wav_path_out, bool &is_original_wav_out,
                               std::map<std::string, std::string> &extracted_tags_out);

    // The tags that decode_foreign_to_wav() gives for a .wav file. For a file that an encoder can take as it is.
    std::map<std::string, std::string> read_wav_tags(const std::string &input_path, const TranscodeOptions &opts);

    // The first samples of a file as a small WAV file, in the format that decode_foreign_to_wav() would write.
    // Throws when that function would refuse the file, as far as the start of the file tells. Reads all of a file only
    // when its start does not show the format.
    std::string convert_start_to_wav(const std::string &input_path, const TranscodeOptions &opts);

    // Bytes of `values` samples (of all channels together) as wide as in the source or, when --pcm-bits changes them,
    // in the output, whichever is wider. encode_wav_to_foreign() holds at most about two such copies.
    uint64_t widest_pcm_bytes(uint64_t values, int source_bits, int target_pcm_bits) noexcept;

    // Encodes a canonical RIFF/RF64 WAV file into any foreign lossless or lossy output
    // format (or stdout '-'), propagating metadata tags when `opts.copy_tags` is true.
    // Writes via a sibling temp file + rename so failures leave no partial output.
    // Throws std::runtime_error on unsupported output format, missing FFmpeg, or I/O error.
    void encode_wav_to_foreign(const std::string &wav_in_path, const std::string &output_path, AudioFormat out_fmt,
                               const TranscodeOptions &opts, const std::map<std::string, std::string> &tags);

} // namespace takio

#endif // TAK_IO_AUDIO_TRANSCODER_HPP
