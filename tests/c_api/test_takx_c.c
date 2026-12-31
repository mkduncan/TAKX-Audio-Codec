/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 mkduncan
 * Pure C11 test harness for include/takx/takx.h.
 */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS 1
#else
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif

#include "takx/takx.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct mem_buf {
    uint8_t *data;
    size_t size;
    size_t cap;
    size_t pos;
    int fail_after;
} mem_buf;

static void mem_buf_free(mem_buf *b) {
    free(b->data);
    memset(b, 0, sizeof(*b));
}

static int64_t mem_read_cb(void *ud, void *dst, size_t bytes) {
    mem_buf *b = (mem_buf *)ud;
    if (b->fail_after >= 0 && b->pos >= (size_t)b->fail_after) return -1;
    size_t rem = b->size - b->pos;
    size_t take = (bytes < rem) ? bytes : rem;
    if (take > 0u) {
        memcpy(dst, b->data + b->pos, take);
        b->pos += take;
    }
    return (int64_t)take;
}

static int64_t mem_seek_cb(void *ud, int64_t offset, takx_seek_whence whence) {
    mem_buf *b = (mem_buf *)ud;
    int64_t base = 0;
    if (whence == TAKX_SEEK_CUR)
        base = (int64_t)b->pos;
    else if (whence == TAKX_SEEK_END)
        base = (int64_t)b->size;
    else if (whence != TAKX_SEEK_SET)
        return -1;
    int64_t next = base + offset;
    if (next < 0 || (uint64_t)next > (uint64_t)b->size) return -1;
    b->pos = (size_t)next;
    return next;
}

static int64_t mem_write_cb(void *ud, const void *src, size_t bytes) {
    mem_buf *b = (mem_buf *)ud;
    if (b->fail_after >= 0 && b->pos + bytes > (size_t)b->fail_after) return -1;
    if (b->pos + bytes > b->cap) {
        size_t ncap = (b->cap == 0u) ? 4096u : b->cap;
        while (ncap < b->pos + bytes) ncap *= 2u;
        uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
        if (!nd) return -1;
        b->data = nd;
        b->cap = ncap;
    }
    if (bytes > 0u) {
        memcpy(b->data + b->pos, src, bytes);
        b->pos += bytes;
        if (b->pos > b->size) b->size = b->pos;
    }
    return (int64_t)bytes;
}

static int slurp_file(const char *path, uint8_t **out_data, size_t *out_size) {
    *out_data = NULL;
    *out_size = 0u;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    if (sz > 0) {
        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
        if (!buf) {
            fclose(f);
            return -1;
        }
        if (fread(buf, 1u, (size_t)sz, f) != (size_t)sz) {
            free(buf);
            fclose(f);
            return -1;
        }
        *out_data = buf;
        *out_size = (size_t)sz;
    }
    fclose(f);
    return 0;
}

static int write_file(const char *path, const uint8_t *data, size_t size) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int ok = (size == 0u || fwrite(data, 1u, size, f) == size);
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "CHECK failed at line %d: %s\n", __LINE__, #cond);                                         \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

static int encode_frames(mem_buf *out, const int16_t *pcm, size_t frames) {
    takx_encoder_callbacks cb = {mem_write_cb, mem_seek_cb, out};
    takx_encoder_config cfg;
    takx_encoder_config_init(&cfg);
    cfg.sample_format = TAKX_SAMPLE_INT16;
    cfg.channels = 1u;
    cfg.sample_rate = 44100u;
    cfg.preset = 0;
    cfg.threads = 1;
    takx_encoder *enc = NULL;
    CHECK(takx_encoder_create(&cb, &cfg, &enc) == TAKX_OK);
    CHECK(takx_encoder_write_frames(enc, pcm, frames) == TAKX_OK);
    CHECK(takx_encoder_finish(enc) == TAKX_OK);
    takx_encoder_destroy(enc);
    return 0;
}

/* A stream with `tail` after its footer: length, audio, and seeking are those of the stream, and its tags cannot be
 * rewritten unless the tail is empty. */
static int check_tail(const mem_buf *stream, const int16_t *pcm, size_t frames, const uint8_t *tail, size_t tail_size) {
    mem_buf in = {NULL, 0u, 0u, 0u, -1};
    CHECK(mem_write_cb(&in, stream->data, stream->size) == (int64_t)stream->size);
    CHECK(mem_write_cb(&in, tail, tail_size) == (int64_t)tail_size);
    int16_t *got_pcm = (int16_t *)malloc((frames + 1u) * sizeof(int16_t));
    CHECK(got_pcm != NULL);

    for (int seekable = 1; seekable >= 0; --seekable) {
        in.pos = 0u;
        takx_decoder_callbacks cb = {mem_read_cb, seekable ? mem_seek_cb : NULL, &in};
        takx_decoder *dec = NULL;
        CHECK(takx_decoder_open(&cb, NULL, &dec) == TAKX_OK);
        takx_stream_info info;
        CHECK(takx_decoder_get_info(dec, &info) == TAKX_OK && info.total_samples == frames);
        uint64_t trailing = 99u;
        CHECK(takx_decoder_get_trailing_bytes(dec, &trailing) == (seekable ? TAKX_OK : TAKX_ERR_UNSUPPORTED));
        CHECK(trailing == (seekable ? tail_size : 0u));
        size_t total = 0u, got = 0u;
        do {
            CHECK(takx_decoder_read_frames(dec, got_pcm + total, frames + 1u - total, &got) == TAKX_OK);
            total += got;
        } while (got > 0u);
        CHECK(total == frames && memcmp(got_pcm, pcm, frames * sizeof(int16_t)) == 0);
        if (seekable) {
            CHECK(takx_decoder_seek(dec, frames - 5u) == TAKX_OK);
            CHECK(takx_decoder_read_frames(dec, got_pcm, 5u, &got) == TAKX_OK && got == 5u);
            CHECK(memcmp(got_pcm, pcm + frames - 5u, 5u * sizeof(int16_t)) == 0);
            CHECK(takx_decoder_seek(dec, frames + 1u) == TAKX_ERR_OUT_OF_RANGE);
        }
        takx_decoder_close(dec);
    }

    mem_buf out = {NULL, 0u, 0u, 0u, -1};
    in.pos = 0u;
    takx_decoder_callbacks rcb = {mem_read_cb, NULL, &in};
    takx_encoder_callbacks wcb = {mem_write_cb, NULL, &out};
    takx_tag_entry tag = {"TITLE", "New"};
    CHECK(takx_rewrite_tags(&rcb, &wcb, &tag, 1u) == ((tail_size > 0u) ? TAKX_ERR_FORMAT : TAKX_OK));
    mem_buf_free(&out);
    mem_buf_free(&in);
    free(got_pcm);
    return 0;
}

static int run_trailing_data_test(void) {
    enum { kLong = 60000, kShort = 700 };
    int16_t *pcm = (int16_t *)malloc(kLong * sizeof(int16_t));
    CHECK(pcm != NULL);
    for (size_t i = 0u; i < (size_t)kLong; ++i) pcm[i] = (int16_t)((i * 131u) ^ (i * 17u));
    mem_buf a = {NULL, 0u, 0u, 0u, -1};
    mem_buf b = {NULL, 0u, 0u, 0u, -1};
    CHECK(encode_frames(&a, pcm, kLong) == 0);
    CHECK(encode_frames(&b, pcm, kShort) == 0);
    uint8_t id3v1[128] = {'T', 'A', 'G'};

    uint64_t unused = 0u;
    CHECK(takx_decoder_get_trailing_bytes(NULL, &unused) == TAKX_ERR_INVALID_ARG);
    CHECK(check_tail(&a, pcm, kLong, a.data, 0u) == 0);
    CHECK(check_tail(&a, pcm, kLong, b.data, b.size) == 0);
    CHECK(check_tail(&b, pcm, kShort, a.data, a.size) == 0);
    CHECK(check_tail(&a, pcm, kLong, a.data, a.size) == 0);
    CHECK(check_tail(&a, pcm, kLong, (const uint8_t *)"junk", 4u) == 0);
    CHECK(check_tail(&a, pcm, kLong, id3v1, sizeof(id3v1)) == 0);
    mem_buf_free(&a);
    mem_buf_free(&b);
    free(pcm);
    return 0;
}

static int check_values(const mem_buf *stream, const takx_tag_sized *want, size_t count) {
    mem_buf in = {stream->data, stream->size, stream->cap, 0u, -1};
    takx_decoder_callbacks cb = {mem_read_cb, mem_seek_cb, &in};
    takx_decoder *dec = NULL;
    CHECK(takx_decoder_open(&cb, NULL, &dec) == TAKX_OK);
    CHECK(takx_decoder_get_tag_count(dec) == count);
    for (size_t i = 0u; i < count; ++i) {
        takx_tag_sized got;
        CHECK(takx_decoder_get_tag_sized(dec, i, &got) == TAKX_OK);
        CHECK(got.key_len == want[i].key_len && memcmp(got.key, want[i].key, got.key_len) == 0);
        CHECK(got.value_len == want[i].value_len);
        CHECK(got.value_len == 0u || memcmp(got.value, want[i].value, got.value_len) == 0);
    }
    takx_tag_sized none;
    CHECK(takx_decoder_get_tag_sized(dec, count, &none) == TAKX_ERR_OUT_OF_RANGE);
    CHECK(takx_decoder_get_tag_sized(dec, 0u, NULL) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_decoder_get_tag_sized(NULL, 0u, &none) == TAKX_ERR_INVALID_ARG);
    takx_decoder_close(dec);
    return 0;
}

/* Tags with several values are stored and rewritten whole by the functions that take lengths. */
static int run_several_values_test(void) {
    static const char artists[] = "One\0Two\0Three";
    static const char odd_key[] = "A\0B";
    const takx_tag_sized tags[4] = {{odd_key, sizeof(odd_key) - 1u, "x", 1u},
                                    {"ARTIST", 6u, artists, sizeof(artists) - 1u},
                                    {"EMPTY", 5u, NULL, 0u},
                                    {"TITLE", 5u, "Old\0", 4u}};
    int16_t pcm[600];
    for (size_t i = 0u; i < 600u; ++i) pcm[i] = (int16_t)(i * 37u);

    mem_buf a = {NULL, 0u, 0u, 0u, -1};
    takx_encoder_callbacks ecb = {mem_write_cb, mem_seek_cb, &a};
    takx_encoder_config cfg;
    takx_encoder_config_init(&cfg);
    cfg.sample_format = TAKX_SAMPLE_INT16;
    cfg.channels = 1u;
    cfg.sample_rate = 44100u;
    cfg.threads = 1;
    takx_encoder *enc = NULL;
    CHECK(takx_encoder_create(&ecb, &cfg, &enc) == TAKX_OK);
    for (size_t i = 0u; i < 4u; ++i) CHECK(takx_encoder_add_tag_sized(enc, &tags[i]) == TAKX_OK);
    const takx_tag_sized no_key = {NULL, 3u, "x", 1u};
    const takx_tag_sized empty_key = {"KEY", 0u, "x", 1u};
    const takx_tag_sized no_value = {"KEY", 3u, NULL, 1u};
    CHECK(takx_encoder_add_tag_sized(NULL, &tags[0]) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_encoder_add_tag_sized(enc, NULL) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_encoder_add_tag_sized(enc, &no_key) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_encoder_add_tag_sized(enc, &empty_key) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_encoder_add_tag_sized(enc, &no_value) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_encoder_write_frames(enc, pcm, 600u) == TAKX_OK);
    CHECK(takx_encoder_add_tag_sized(enc, &tags[0]) == TAKX_ERR_STATE);
    CHECK(takx_encoder_finish(enc) == TAKX_OK);
    takx_encoder_destroy(enc);
    CHECK(check_values(&a, tags, 4u) == 0);

    /* One tag changes; the others are as they were. */
    takx_tag_sized edited[4];
    memcpy(edited, tags, sizeof(tags));
    edited[3].value = "New";
    edited[3].value_len = 3u;
    mem_buf b = {NULL, 0u, 0u, 0u, -1};
    takx_decoder_callbacks rcb = {mem_read_cb, NULL, &a};
    takx_encoder_callbacks wcb = {mem_write_cb, NULL, &b};
    a.pos = 0u;
    CHECK(takx_rewrite_tags_sized(&rcb, &wcb, edited, 4u) == TAKX_OK);
    CHECK(check_values(&b, edited, 4u) == 0);
    mem_buf_free(&b);
    b.fail_after = -1;

    /* A key that appears twice, and a tag without key or value, are refused before anything is written. */
    const takx_tag_sized twice[2] = {{"ARTIST", 6u, "One", 3u}, {"ARTIST", 6u, "Two", 3u}};
    CHECK(takx_rewrite_tags_sized(&rcb, &wcb, twice, 2u) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_rewrite_tags_sized(&rcb, &wcb, &no_key, 1u) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_rewrite_tags_sized(&rcb, &wcb, &empty_key, 1u) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_rewrite_tags_sized(&rcb, &wcb, &no_value, 1u) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_rewrite_tags_sized(&rcb, &wcb, NULL, 1u) == TAKX_ERR_INVALID_ARG);
    CHECK(b.size == 0u);

    /* What takx.h says about takx_rewrite_tags(): the value ends at the first NUL. */
    const takx_tag_entry shortened = {"ARTIST", artists};
    a.pos = 0u;
    CHECK(takx_rewrite_tags(&rcb, &wcb, &shortened, 1u) == TAKX_OK);
    const takx_tag_sized first_only = {"ARTIST", 6u, "One", 3u};
    CHECK(check_values(&b, &first_only, 1u) == 0);
    mem_buf_free(&b);
    mem_buf_free(&a);
    return 0;
}

static int run_self_test(void) {
    CHECK(takx_c_api_version() == TAKX_C_API_VERSION);
    CHECK(takx_library_version_string() != NULL && strlen(takx_library_version_string()) >= 5u);
    CHECK(strcmp(takx_status_string(TAKX_OK), "ok") == 0);
    CHECK(takx_status_string((takx_status)-999) != NULL);
    CHECK(takx_sample_format_bits(TAKX_SAMPLE_INT8) == 8u);
    CHECK(takx_sample_format_bits(TAKX_SAMPLE_INT16) == 16u);
    CHECK(takx_sample_format_bits(TAKX_SAMPLE_INT24) == 24u);
    CHECK(takx_sample_format_bits(TAKX_SAMPLE_INT32) == 32u);
    CHECK(takx_sample_format_bits(TAKX_SAMPLE_FLOAT32) == 32u);
    CHECK(takx_sample_format_bits(TAKX_SAMPLE_FLOAT64) == 64u);
    CHECK(takx_sample_format_bits((takx_sample_format)99) == 0u);

    /* NULL / invalid arg checks. */
    takx_decoder_close(NULL);
    takx_encoder_destroy(NULL);
    CHECK(takx_decoder_get_tag_count(NULL) == 0u);
    takx_decoder *dec = NULL;
    CHECK(takx_decoder_open(NULL, NULL, &dec) == TAKX_ERR_INVALID_ARG);
    CHECK(takx_decoder_open(NULL, NULL, NULL) == TAKX_ERR_INVALID_ARG);
    takx_encoder *enc = NULL;
    CHECK(takx_encoder_create(NULL, NULL, &enc) == TAKX_ERR_INVALID_ARG);

    /* Encode empty + tagged + odd chunking + unknown length -> seek/patch + decode unseekable & seekable. */
    int16_t pcm[2500];
    for (size_t i = 0; i < 2500u; ++i) pcm[i] = (int16_t)((i * 131u) ^ (i * 17u));

    mem_buf out = {NULL, 0u, 0u, 0u, -1};
    takx_encoder_callbacks ecb = {mem_write_cb, mem_seek_cb, &out};
    takx_encoder_config ecfg;
    takx_encoder_config_init(&ecfg);
    ecfg.sample_format = TAKX_SAMPLE_INT16;
    ecfg.channels = 2u;
    ecfg.sample_rate = 44100u;
    ecfg.preset = 1;
    ecfg.threads = 2;
    ecfg.total_samples = 0u; /* unknown until finish -> patched via mem_seek_cb */

    CHECK(takx_encoder_create(&ecb, &ecfg, &enc) == TAKX_OK);
    CHECK(takx_encoder_add_tag(enc, "ARTIST", "TAKX C Test") == TAKX_OK);
    CHECK(takx_encoder_add_tag(enc, "TITLE", "Unit") == TAKX_OK);
    CHECK(takx_encoder_add_tag(enc, "", "bad") == TAKX_ERR_INVALID_ARG);
    CHECK(takx_encoder_write_frames(enc, pcm, 333u) == TAKX_OK);
    CHECK(takx_encoder_add_tag(enc, "LATE", "nope") == TAKX_ERR_STATE);
    CHECK(takx_encoder_write_frames(enc, pcm + 333u * 2u, 1250u - 333u) == TAKX_OK);
    CHECK(takx_encoder_finish(enc) == TAKX_OK);
    CHECK(takx_encoder_finish(enc) == TAKX_ERR_STATE);
    takx_encoder_destroy(enc);

    /* Decode unseekable first (must expose header total_samples, tags, exact PCM, MD5 verified). */
    mem_buf in = {out.data, out.size, out.cap, 0u, -1};
    takx_decoder_callbacks dcb_ns = {mem_read_cb, NULL, &in};
    CHECK(takx_decoder_open(&dcb_ns, NULL, &dec) == TAKX_OK);
    takx_stream_info info;
    CHECK(takx_decoder_get_info(dec, &info) == TAKX_OK);
    CHECK(info.sample_rate == 44100u && info.channels == 2u && info.bits_per_sample == 16u);
    CHECK(info.total_samples == 1250u && info.tag_count == 2u && info.has_tags == 1u);
    const char *val = NULL;
    size_t vlen = 0u;
    CHECK(takx_decoder_find_tag(dec, "ARTIST", &val, &vlen) == TAKX_OK);
    CHECK(vlen == 11u && strcmp(val, "TAKX C Test") == 0);
    CHECK(takx_decoder_find_tag(dec, "MISSING", &val, &vlen) == TAKX_ERR_OUT_OF_RANGE);
    CHECK(takx_decoder_seek(dec, 0u) == TAKX_ERR_UNSUPPORTED);
    int16_t got_pcm[2500];
    size_t got = 0u, tot = 0u;
    while (tot < 1250u) {
        CHECK(takx_decoder_read_frames(dec, got_pcm + tot * 2u, 137u, &got) == TAKX_OK);
        if (got == 0u) break;
        tot += got;
    }
    CHECK(tot == 1250u);
    CHECK(takx_decoder_read_frames(dec, got_pcm, 16u, &got) == TAKX_OK && got == 0u);
    CHECK(memcmp(pcm, got_pcm, sizeof(pcm)) == 0);
    takx_decoder_close(dec);

    /* Corrupt a byte inside the encoded stream and verify non-OK return code. */
    if (out.size > 80u) {
        uint8_t saved = out.data[out.size - 10u];
        out.data[out.size - 10u] ^= 0xFFu;
        in.pos = 0u;
        takx_decoder_callbacks dcb_s = {mem_read_cb, mem_seek_cb, &in};
        takx_status st = takx_decoder_open(&dcb_s, NULL, &dec);
        if (st == TAKX_OK) {
            while (takx_decoder_read_frames(dec, got_pcm, 512u, &got) == TAKX_OK && got > 0u) {
            }
            st = takx_decoder_read_frames(dec, got_pcm, 512u, &got);
            takx_decoder_close(dec);
        }
        out.data[out.size - 10u] = saved;
        CHECK(st == TAKX_ERR_CORRUPT || st == TAKX_ERR_FORMAT);
    }

    /* Truncated / write-error check. */
    mem_buf bad_out = {NULL, 0u, 0u, 0u, 16};
    takx_encoder_callbacks bad_ecb = {mem_write_cb, NULL, &bad_out};
    CHECK(takx_encoder_create(&bad_ecb, &ecfg, &enc) == TAKX_OK);
    CHECK(takx_encoder_write_frames(enc, pcm, 16u) == TAKX_ERR_IO);
    takx_encoder_destroy(enc);
    mem_buf_free(&bad_out);

    /* Empty (0-sample) stream roundtrip. */
    mem_buf empty_out = {NULL, 0u, 0u, 0u, -1};
    takx_encoder_callbacks empty_ecb = {mem_write_cb, NULL, &empty_out};
    CHECK(takx_encoder_create(&empty_ecb, &ecfg, &enc) == TAKX_OK);
    CHECK(takx_encoder_finish(enc) == TAKX_OK);
    takx_encoder_destroy(enc);
    mem_buf empty_in = {empty_out.data, empty_out.size, empty_out.cap, 0u, -1};
    takx_decoder_callbacks empty_dcb = {mem_read_cb, mem_seek_cb, &empty_in};
    CHECK(takx_decoder_open(&empty_dcb, NULL, &dec) == TAKX_OK);
    CHECK(takx_decoder_get_info(dec, &info) == TAKX_OK && info.total_samples == 0u);
    CHECK(takx_decoder_read_frames(dec, got_pcm, 8u, &got) == TAKX_OK && got == 0u);
    CHECK(takx_decoder_seek(dec, 0u) == TAKX_OK);
    CHECK(takx_decoder_seek(dec, 1u) == TAKX_ERR_OUT_OF_RANGE);
    takx_decoder_close(dec);
    mem_buf_free(&empty_out);

    mem_buf_free(&out);
    CHECK(run_trailing_data_test() == 0);
    CHECK(run_several_values_test() == 0);
    printf("C API self-test PASS (API v%u.%u.%u, lib %s)\n", TAKX_C_API_VERSION_MAJOR, TAKX_C_API_VERSION_MINOR,
           TAKX_C_API_VERSION_PATCH, takx_library_version_string());
    return 0;
}

static int run_decode(const char *in_path, const char *out_path, size_t chunk, int noseek, int verify_md5) {
    uint8_t *raw = NULL;
    size_t rsz = 0u;
    if (slurp_file(in_path, &raw, &rsz) != 0) return 2;
    mem_buf mb = {raw, rsz, rsz, 0u, -1};
    takx_decoder_callbacks cb = {mem_read_cb, noseek ? NULL : mem_seek_cb, &mb};
    takx_decoder_options opts;
    takx_decoder_options_init(&opts);
    opts.verify_md5 = verify_md5;
    takx_decoder *dec = NULL;
    takx_status st = takx_decoder_open(&cb, &opts, &dec);
    if (st != TAKX_OK) {
        fprintf(stderr, "open %s failed: %s\n", in_path, takx_status_string(st));
        free(raw);
        return 1;
    }
    takx_stream_info info;
    takx_decoder_get_info(dec, &info);
    mem_buf pcm = {NULL, 0u, 0u, 0u, -1};
    uint8_t *tmp = (uint8_t *)malloc(chunk * info.bytes_per_frame);
    if (!tmp) {
        takx_decoder_close(dec);
        free(raw);
        return 1;
    }
    for (;;) {
        size_t got = 0u;
        st = takx_decoder_read_frames(dec, tmp, chunk, &got);
        if (st != TAKX_OK) {
            fprintf(stderr, "read %s failed: %s\n", in_path, takx_status_string(st));
            break;
        }
        if (got == 0u) break;
        if (mem_write_cb(&pcm, tmp, got * info.bytes_per_frame) < 0) {
            st = TAKX_ERR_NO_MEMORY;
            break;
        }
    }
    if (st == TAKX_OK && out_path != NULL) {
        if (write_file(out_path, pcm.data, pcm.size) != 0) st = TAKX_ERR_IO;
    }
    free(tmp);
    mem_buf_free(&pcm);
    takx_decoder_close(dec);
    free(raw);
    return (st == TAKX_OK) ? 0 : 1;
}

static int run_seek_check(const char *in_path, const char *ref_pcm_path) {
    uint8_t *raw = NULL, *ref = NULL;
    size_t rsz = 0u, refsz = 0u;
    if (slurp_file(in_path, &raw, &rsz) != 0 || slurp_file(ref_pcm_path, &ref, &refsz) != 0) {
        free(raw);
        free(ref);
        return 2;
    }
    mem_buf mb = {raw, rsz, rsz, 0u, -1};
    takx_decoder_callbacks cb = {mem_read_cb, mem_seek_cb, &mb};
    takx_decoder *dec = NULL;
    if (takx_decoder_open(&cb, NULL, &dec) != TAKX_OK) {
        free(raw);
        free(ref);
        return 1;
    }
    takx_stream_info info;
    takx_decoder_get_info(dec, &info);
    int rc = 0;
    uint64_t positions[6] = {0u,
                             info.total_samples / 5u,
                             info.total_samples / 2u,
                             (info.total_samples * 3u) / 4u,
                             (info.total_samples > 7u) ? (info.total_samples - 7u) : 0u,
                             info.total_samples};
    uint8_t *buf = (uint8_t *)malloc(256u * info.bytes_per_frame);
    if (!buf) rc = 1;
    for (int i = 0; i < 6 && rc == 0; ++i) {
        uint64_t pos = positions[i];
        if (takx_decoder_seek(dec, pos) != TAKX_OK) {
            fprintf(stderr, "seek %llu failed on %s\n", (unsigned long long)pos, in_path);
            rc = 1;
            break;
        }
        size_t want = (pos < info.total_samples)
                          ? (size_t)((info.total_samples - pos < 256u) ? (info.total_samples - pos) : 256u)
                          : 16u;
        size_t got = 0u;
        if (takx_decoder_read_frames(dec, buf, want, &got) != TAKX_OK) {
            rc = 1;
            break;
        }
        if (pos == info.total_samples) {
            if (got != 0u) rc = 1;
        } else {
            size_t off = (size_t)pos * info.bytes_per_frame;
            if (got == 0u || off + got * info.bytes_per_frame > refsz ||
                memcmp(buf, ref + off, got * info.bytes_per_frame) != 0) {
                fprintf(stderr, "seek PCM mismatch at %llu on %s\n", (unsigned long long)pos, in_path);
                rc = 1;
                break;
            }
        }
    }
    free(buf);
    takx_decoder_close(dec);
    free(raw);
    free(ref);
    return rc;
}

static int run_encode(int argc, char **argv) {
    /* --encode in.pcm out.takx fmt ch sr mask preset max_comp threads [--head f] [--tail f] [--unknown-len] */
    if (argc < 11) return 2;
    const char *in_path = argv[2];
    const char *out_path = argv[3];
    int fmt = atoi(argv[4]);
    int ch = atoi(argv[5]);
    uint32_t sr = (uint32_t)strtoul(argv[6], NULL, 10);
    uint32_t mask = (uint32_t)strtoul(argv[7], NULL, 0);
    int preset = atoi(argv[8]);
    int max_comp = atoi(argv[9]);
    int threads = atoi(argv[10]);
    const char *head_path = NULL;
    const char *tail_path = NULL;
    int unknown_len = 0;
    int extra_search = 0;
    for (int i = 11; i < argc; ++i) {
        if (strcmp(argv[i], "--head") == 0 && i + 1 < argc)
            head_path = argv[++i];
        else if (strcmp(argv[i], "--tail") == 0 && i + 1 < argc)
            tail_path = argv[++i];
        else if (strcmp(argv[i], "--unknown-len") == 0)
            unknown_len = 1;
        else if (strcmp(argv[i], "--extra") == 0)
            extra_search = 1;
    }

    uint8_t *pcm = NULL, *head = NULL, *tail = NULL;
    size_t ps = 0u, hs = 0u, ts = 0u;
    if (slurp_file(in_path, &pcm, &ps) != 0) return 2;
    if (head_path && slurp_file(head_path, &head, &hs) != 0) {
        free(pcm);
        return 2;
    }
    if (tail_path && slurp_file(tail_path, &tail, &ts) != 0) {
        free(pcm);
        free(head);
        return 2;
    }

    takx_encoder_config cfg;
    takx_encoder_config_init(&cfg);
    cfg.sample_format = (takx_sample_format)fmt;
    cfg.channels = (uint16_t)ch;
    cfg.sample_rate = sr;
    cfg.channel_mask = mask;
    uint32_t bpf = (uint32_t)ch * (takx_sample_format_bits(cfg.sample_format) / 8u);
    uint64_t total_frames = (bpf > 0u) ? (uint64_t)(ps / bpf) : 0u;
    cfg.total_samples = unknown_len ? 0u : total_frames;
    cfg.preset = preset;
    cfg.extra_search = extra_search;
    cfg.max_compression = max_comp;
    cfg.threads = threads;
    cfg.wave_head = head;
    cfg.wave_head_size = hs;
    cfg.wave_tail = tail;
    cfg.wave_tail_size = ts;

    mem_buf out = {NULL, 0u, 0u, 0u, -1};
    takx_encoder_callbacks cb = {mem_write_cb, mem_seek_cb, &out};
    takx_encoder *enc = NULL;
    takx_status st = takx_encoder_create(&cb, &cfg, &enc);
    if (st == TAKX_OK) {
        size_t sent = 0u;
        size_t step = 1021u; /* irregular chunk size to test streaming buffering */
        while (sent < (size_t)total_frames && st == TAKX_OK) {
            size_t n = ((size_t)total_frames - sent < step) ? ((size_t)total_frames - sent) : step;
            st = takx_encoder_write_frames(enc, pcm + sent * bpf, n);
            sent += n;
        }
        if (st == TAKX_OK) st = takx_encoder_finish(enc);
        takx_encoder_destroy(enc);
    }
    int rc = (st == TAKX_OK && write_file(out_path, out.data, out.size) == 0) ? 0 : 1;
    if (st != TAKX_OK) fprintf(stderr, "encode %s failed: %s\n", in_path, takx_status_string(st));
    mem_buf_free(&out);
    free(pcm);
    free(head);
    free(tail);
    return rc;
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "--self-test") == 0) return run_self_test();
    if (strcmp(argv[1], "--decode") == 0 && argc >= 4) {
        size_t chunk = 4096u;
        int noseek = 0;
        int verify_md5 = 1;
        for (int i = 4; i < argc; ++i) {
            if (strcmp(argv[i], "--chunk") == 0 && i + 1 < argc)
                chunk = (size_t)strtoul(argv[++i], NULL, 10);
            else if (strcmp(argv[i], "--noseek") == 0)
                noseek = 1;
            else if (strcmp(argv[i], "--no-md5") == 0)
                verify_md5 = 0;
        }
        return run_decode(argv[2], strcmp(argv[3], "-") == 0 ? NULL : argv[3], chunk, noseek, verify_md5);
    }
    if (strcmp(argv[1], "--seek-check") == 0 && argc == 4) return run_seek_check(argv[2], argv[3]);
    if (strcmp(argv[1], "--encode") == 0) return run_encode(argc, argv);
    fprintf(stderr, "Unknown arguments\n");
    return 2;
}
