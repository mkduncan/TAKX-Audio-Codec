/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 mkduncan
 */
#ifndef TAKX_C_API_H
#define TAKX_C_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Semantic version of the TAK-X C11 ABI/API (independent of library release version). */
#define TAKX_C_API_VERSION_MAJOR 1u
#define TAKX_C_API_VERSION_MINOR 3u
#define TAKX_C_API_VERSION_PATCH 0u
#define TAKX_C_API_VERSION_ENCODE(maj, min, pat)                                                                       \
    ((((uint32_t)(maj)) << 16u) | (((uint32_t)(min)) << 8u) | ((uint32_t)(pat)))
#define TAKX_C_API_VERSION                                                                                             \
    TAKX_C_API_VERSION_ENCODE(TAKX_C_API_VERSION_MAJOR, TAKX_C_API_VERSION_MINOR, TAKX_C_API_VERSION_PATCH)

#if defined(_WIN32) || defined(__CYGWIN__)
#if defined(TAKX_BUILDING_SHARED)
#define TAKX_API __declspec(dllexport)
#elif defined(TAKX_USE_SHARED)
#define TAKX_API __declspec(dllimport)
#else
#define TAKX_API
#endif
#elif defined(__GNUC__) && __GNUC__ >= 4 && defined(TAKX_BUILDING_SHARED)
#define TAKX_API __attribute__((visibility("default")))
#else
#define TAKX_API
#endif

/** Status codes returned by all TAK-X C API entry points (no exceptions cross this boundary). */
#ifdef __cplusplus
typedef enum takx_status : int {
#else
typedef enum takx_status {
#endif
    TAKX_OK = 0,
    TAKX_ERR_INVALID_ARG = -1,
    TAKX_ERR_IO = -2,
    TAKX_ERR_FORMAT = -3,
    TAKX_ERR_CORRUPT = -4,
    TAKX_ERR_UNSUPPORTED = -5,
    TAKX_ERR_NO_MEMORY = -6,
    TAKX_ERR_OUT_OF_RANGE = -7,
    TAKX_ERR_STATE = -8,
    TAKX_ERR_INTERNAL = -9
} takx_status;

/** Interleaved canonical little-endian PCM sample formats (matching WAV and TKX2). */
#ifdef __cplusplus
typedef enum takx_sample_format : int {
#else
typedef enum takx_sample_format {
#endif
    TAKX_SAMPLE_INT8 = 0,    /**< Unsigned 8-bit PCM (0..255, matching WAV). */
    TAKX_SAMPLE_INT16 = 1,   /**< Signed 16-bit little-endian PCM. */
    TAKX_SAMPLE_INT24 = 2,   /**< Signed 24-bit little-endian packed PCM (3 bytes/sample). */
    TAKX_SAMPLE_INT32 = 3,   /**< Signed 32-bit little-endian PCM. */
    TAKX_SAMPLE_FLOAT32 = 4, /**< IEEE-754 32-bit float little-endian (bit-exact). */
    TAKX_SAMPLE_FLOAT64 = 5  /**< IEEE-754 64-bit float little-endian (bit-exact). */
} takx_sample_format;

/** Origin selector for seek callbacks. */
#ifdef __cplusplus
typedef enum takx_seek_whence : int {
#else
typedef enum takx_seek_whence {
#endif
    TAKX_SEEK_SET = 0,
    TAKX_SEEK_CUR = 1,
    TAKX_SEEK_END = 2
} takx_seek_whence;

/** Read callback: returns bytes read (>0), 0 on EOF, or <0 on I/O error. */
typedef int64_t (*takx_read_fn)(void *user_data, void *dst, size_t bytes);

/** Seek callback: returns new absolute byte offset (>=0), or <0 on error. */
typedef int64_t (*takx_seek_fn)(void *user_data, int64_t offset, takx_seek_whence whence);

/** Write callback: returns bytes written (must equal bytes for success), or <0 on error. */
typedef int64_t (*takx_write_fn)(void *user_data, const void *src, size_t bytes);

/** Stream metadata reported by takx_decoder_get_info(). */
typedef struct takx_stream_info {
    uint32_t struct_size;
    uint8_t format_version;
    uint8_t sample_format; /**< One of takx_sample_format. */
    uint8_t bits_per_sample;
    uint8_t flags; /**< Raw TKX2 header flags byte. */
    uint16_t channels;
    uint8_t is_lossy;
    uint8_t lossy_quality;
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t bytes_per_frame; /**< channels * (bits_per_sample / 8). */
    uint64_t total_samples;   /**< Samples per channel (0 if unknown on an unseekable stream before EOF). */
    uint64_t total_frames;    /**< Encoded TKX2 audio frame count (0 if unknown before EOF). */
    uint8_t has_seek_table;
    uint8_t has_md5;
    uint8_t has_tags;
    uint8_t has_wave_meta;
    uint32_t tag_count;
    uint8_t md5[16]; /**< Canonical interleaved PCM MD5 when has_md5 != 0. */
} takx_stream_info;

/**
 * A tag with the lengths of its key and value, for takx_decoder_get_tag_sized(), takx_encoder_add_tag_sized(), and
 * takx_rewrite_tags_sized(). A tag with several values, such as two artists or two pictures, holds them in one string
 * with a NUL between each two, and value_len counts those NULs.
 * @since C API 1.3.0
 */
typedef struct takx_tag_sized {
    const char *key; /**< Non-NULL UTF-8 key. */
    size_t key_len;  /**< Bytes in key, at least 1. */
    const char *value;
    size_t value_len; /**< Bytes in value. value may be NULL when this is 0. */
} takx_tag_sized;

/** Callbacks for reading a TKX2 stream. seek may be NULL for non-seekable streams. */
typedef struct takx_decoder_callbacks {
    takx_read_fn read;
    takx_seek_fn seek;
    void *user_data;
} takx_decoder_callbacks;

/** Optional decoder configuration; initialize with takx_decoder_options_init(). */
typedef struct takx_decoder_options {
    uint32_t struct_size;
    int verify_md5; /**< Non-zero (default) verifies footer MD5 on sequential full-stream EOF. */
} takx_decoder_options;

/** Callbacks for writing a TKX2 stream. seek is optional (patches header total_samples on finish). */
typedef struct takx_encoder_callbacks {
    takx_write_fn write;
    takx_seek_fn seek;
    void *user_data;
} takx_encoder_callbacks;

/** Encoder configuration; initialize with takx_encoder_config_init(). */
typedef struct takx_encoder_config {
    uint32_t struct_size;
    takx_sample_format sample_format;
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint64_t total_samples;     /**< Exact total sample frames, or 0 if unknown until finish. */
    int preset;                 /**< 0 (fastest) .. 4 (highest compression); default 2. */
    int extra_search;           /**< Non-zero enables -p#e extra search depth. */
    int max_compression;        /**< Non-zero enables -p#m maximum search depth (implies extra_search). */
    int threads;                /**< 0 = auto, 1 = single-threaded, >1 = explicit worker count. */
    int write_seek_table;       /**< Non-zero (default) appends an O(1) SeekTable chunk. */
    int write_md5;              /**< Non-zero (default) computes and writes canonical PCM MD5. */
    int enable_adaptive_frames; /**< Non-zero (default) enables content-adaptive frame splitting. */
    const uint8_t *wave_head;   /**< Optional WAV/RF64 bytes preceding PCM data (matches takc -wm1). */
    size_t wave_head_size;
    const uint8_t *wave_tail; /**< Optional WAV/RF64 bytes following PCM data (matches takc -wm1). */
    size_t wave_tail_size;
} takx_encoder_config;

typedef struct takx_decoder takx_decoder;
typedef struct takx_encoder takx_encoder;

/** Returns the packed C API version compiled into the library (compare against TAKX_C_API_VERSION). */
TAKX_API uint32_t takx_c_api_version(void);

/** Returns the NUL-terminated TAK-X library release version string (e.g. "2.8.0"). */
TAKX_API const char *takx_library_version_string(void);

/** Returns a short static NUL-terminated description for a status code. */
TAKX_API const char *takx_status_string(takx_status status);

/** Returns bits per sample for a valid takx_sample_format, or 0 if invalid. */
TAKX_API uint32_t takx_sample_format_bits(takx_sample_format fmt);

/* --- Decoder API --- */

/** Initializes opts with default decoder settings. */
TAKX_API void takx_decoder_options_init(takx_decoder_options *opts);

/** Opens a TKX2 stream, parses header/footer/seek table/leading tags, and stores the handle in *out_dec. */
TAKX_API takx_status takx_decoder_open(const takx_decoder_callbacks *cb, const takx_decoder_options *opts,
                                       takx_decoder **out_dec);

/** Copies current stream metadata into *out_info (total_samples/md5/tags reflect footer when seekable). */
TAKX_API takx_status takx_decoder_get_info(const takx_decoder *dec, takx_stream_info *out_info);

/**
 * Stores in *out_bytes how many bytes follow the footer of the stream, for example a second stream or junk. Decoding
 * ignores them. Returns TAKX_ERR_UNSUPPORTED and stores 0 when the input is not seekable.
 * @since C API 1.2.0
 */
TAKX_API takx_status takx_decoder_get_trailing_bytes(const takx_decoder *dec, uint64_t *out_bytes);

/** Returns the number of UTF-8 metadata tags parsed from the stream (0 if dec is NULL). */
TAKX_API size_t takx_decoder_get_tag_count(const takx_decoder *dec);

/**
 * Retrieves the key and value of tag `index` (0 <= index < count).
 * Returned pointers are NUL-terminated UTF-8 strings valid until takx_decoder_close() (or next tag chunk).
 * Any of out_key, out_key_len, out_value, out_value_len may be NULL.
 * The value of a tag with several values has a NUL between each two of them. *out_value_len is the length of the whole;
 * strlen() of the value stops at the end of the first.
 */
TAKX_API takx_status takx_decoder_get_tag(const takx_decoder *dec, size_t index, const char **out_key,
                                          size_t *out_key_len, const char **out_value, size_t *out_value_len);

/**
 * Stores tag `index` with the lengths of its key and value in *out_tag, as takx_rewrite_tags_sized() takes it. The
 * pointers are valid as long as those of takx_decoder_get_tag().
 * @since C API 1.3.0
 */
TAKX_API takx_status takx_decoder_get_tag_sized(const takx_decoder *dec, size_t index, takx_tag_sized *out_tag);

/**
 * Looks up a metadata tag by exact NUL-terminated key. Its value may hold NULs, as in takx_decoder_get_tag().
 * Returns TAKX_OK on match, or TAKX_ERR_OUT_OF_RANGE if not present.
 */
TAKX_API takx_status takx_decoder_find_tag(const takx_decoder *dec, const char *key, const char **out_value,
                                           size_t *out_value_len);

/**
 * Decodes up to max_frames interleaved PCM sample frames into pcm_out.
 * Sets *out_frames_read to the number of frames written; returns TAKX_OK with *out_frames_read == 0 at EOF.
 * Output buffer must hold at least max_frames * info.bytes_per_frame bytes.
 */
TAKX_API takx_status takx_decoder_read_frames(takx_decoder *dec, void *pcm_out, size_t max_frames,
                                              size_t *out_frames_read);

/**
 * Seeks the decoder to sample frame `sample_index` (0 <= sample_index <= total_samples when known).
 * Requires a non-NULL seek callback; uses the SeekTable when present and falls back to linear frame scan.
 */
TAKX_API takx_status takx_decoder_seek(takx_decoder *dec, uint64_t sample_index);

/** Closes and frees a decoder handle (NULL-safe). */
TAKX_API void takx_decoder_close(takx_decoder *dec);

/* --- Encoder API --- */

/** Initializes cfg with default lossless encoder settings (preset 2, seek table + MD5 + adaptive frames on). */
TAKX_API void takx_encoder_config_init(takx_encoder_config *cfg);

/**
 * Creates a lossless TKX2 streaming encoder.
 * Emits bytes via cb->write; header emission is deferred until the first write_frames() or finish() call
 * so callers may attach metadata with takx_encoder_add_tag().
 */
TAKX_API takx_status takx_encoder_create(const takx_encoder_callbacks *cb, const takx_encoder_config *cfg,
                                         takx_encoder **out_enc);

/**
 * Adds or replaces a UTF-8 metadata tag prior to the first takx_encoder_write_frames() or finish() call.
 * Takes the value up to its first NUL: of a tag with several values only the first is stored, and the function cannot
 * tell. Use takx_encoder_add_tag_sized() for values that come from takx_decoder_get_tag() or another file.
 */
TAKX_API takx_status takx_encoder_add_tag(takx_encoder *enc, const char *key, const char *value);

/**
 * Like takx_encoder_add_tag(), with the lengths of key and value, so that a tag with several values keeps them all.
 * @since C API 1.3.0
 */
TAKX_API takx_status takx_encoder_add_tag_sized(takx_encoder *enc, const takx_tag_sized *tag);

/** Feeds num_frames interleaved PCM sample frames (num_frames * bytes_per_frame bytes) into the encoder. */
TAKX_API takx_status takx_encoder_write_frames(takx_encoder *enc, const void *pcm_in, size_t num_frames);

/** Flushes remaining buffered audio, writes the SeekTable and footer, and patches the header if needed. */
TAKX_API takx_status takx_encoder_finish(takx_encoder *enc);

/** Destroys and frees an encoder handle without finishing if not already finished (NULL-safe). */
TAKX_API void takx_encoder_destroy(takx_encoder *enc);

/* --- Tag Rewrite API (added in C API 1.1.0) --- */

/** UTF-8 metadata key/value pair for takx_rewrite_tags(). Cannot hold a tag with several values. */
typedef struct takx_tag_entry {
    const char *key;   /**< Non-NULL, non-empty NUL-terminated UTF-8 tag key. */
    const char *value; /**< Non-NULL NUL-terminated UTF-8 tag value. */
} takx_tag_entry;

/**
 * Rewrites the UTF-8 metadata tags of a TKX2 stream without re-encoding or altering audio frames.
 *
 * Verifies the header, footer, and every chunk CRC-32; copies WaveMeta and every raw audio frame
 * chunk verbatim; replaces any existing TagMeta chunk with `tags` (or drops it when tag_count == 0);
 * rebuilds SeekTable byte offsets when the source carries a seek table; and emits an updated header
 * and footer (preserving total_samples, total_frames, and canonical PCM MD5).
 *
 * Reads the input to its end. Returns TAKX_ERR_FORMAT when data follows the footer, because the output would lack it
 * (since C API 1.2.0; takx_decoder_get_trailing_bytes() tells how much). Discard the output unless TAKX_OK is returned.
 *
 * Requires non-NULL in_cb->read and out_cb->write; seek callbacks are ignored.
 *
 * Takes each value up to its first NUL. A tag with several values (two artists, two pictures) keeps only the first of
 * them when its value from takx_decoder_get_tag() is passed on. The function cannot tell this from an edit that removes
 * the others, and returns TAKX_OK. Use takx_rewrite_tags_sized() to keep them.
 * @since C API 1.1.0
 */
TAKX_API takx_status takx_rewrite_tags(const takx_decoder_callbacks *in_cb, const takx_encoder_callbacks *out_cb,
                                       const takx_tag_entry *tags, size_t tag_count);

/**
 * Like takx_rewrite_tags(), with the lengths of each key and value: the tags are written byte for byte as given. To
 * change one tag, get all of them with takx_decoder_get_tag_sized(), replace that one, and pass them on.
 *
 * Returns TAKX_ERR_INVALID_ARG when a key appears twice, because one of the two would be lost. Give several values of
 * one key as one value with a NUL between each two.
 * @since C API 1.3.0
 */
TAKX_API takx_status takx_rewrite_tags_sized(const takx_decoder_callbacks *in_cb, const takx_encoder_callbacks *out_cb,
                                             const takx_tag_sized *tags, size_t tag_count);

#ifdef __cplusplus
}
#endif

#endif /* TAKX_C_API_H */
