/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 mkduncan
 * Minimal C11 example: decodes a .takx file to a standard WAV file using the TAK-X C API.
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

static int64_t file_read_cb(void *ud, void *dst, size_t bytes) {
    FILE *f = (FILE *)ud;
    size_t n = fread(dst, 1u, bytes, f);
    if (n == 0u && ferror(f)) return -1;
    return (int64_t)n;
}

static int64_t file_seek_cb(void *ud, int64_t offset, takx_seek_whence whence) {
    FILE *f = (FILE *)ud;
    int origin = (whence == TAKX_SEEK_SET) ? SEEK_SET : ((whence == TAKX_SEEK_CUR) ? SEEK_CUR : SEEK_END);
#if defined(_WIN32)
    if (_fseeki64(f, offset, origin) != 0) return -1;
    return (int64_t)_ftelli64(f);
#else
    if (fseeko(f, (off_t)offset, origin) != 0) return -1;
    return (int64_t)ftello(f);
#endif
}

static void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8u);
}

static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8u);
    p[2] = (uint8_t)(v >> 16u);
    p[3] = (uint8_t)(v >> 24u);
}

static int write_wav_header(FILE *f, const takx_stream_info *info, uint32_t data_bytes) {
    int is_float = (info->sample_format == TAKX_SAMPLE_FLOAT32 || info->sample_format == TAKX_SAMPLE_FLOAT64);
    int ext = (info->channels > 2u || info->channel_mask != 0u);
    uint32_t fmt_size = ext ? 40u : 16u;
    uint8_t h[68];
    size_t n = 36u;
    memcpy(h, "RIFF", 4u);
    put_u32(h + 4u, 4u + 8u + fmt_size + 8u + data_bytes);
    memcpy(h + 8u, "WAVEfmt ", 8u);
    put_u32(h + 16u, fmt_size);
    put_u16(h + 20u, ext ? 0xFFFEu : (is_float ? 3u : 1u));
    put_u16(h + 22u, info->channels);
    put_u32(h + 24u, info->sample_rate);
    put_u32(h + 28u, info->sample_rate * info->bytes_per_frame);
    put_u16(h + 32u, (uint16_t)info->bytes_per_frame);
    put_u16(h + 34u, info->bits_per_sample);
    if (ext) {
        static const uint8_t guid_pcm[16] = {1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71};
        static const uint8_t guid_flt[16] = {3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71};
        put_u16(h + 36u, 22u);
        put_u16(h + 38u, info->bits_per_sample);
        put_u32(h + 40u, info->channel_mask);
        memcpy(h + 44u, is_float ? guid_flt : guid_pcm, 16u);
        n = 60u;
    }
    memcpy(h + n, "data", 4u);
    put_u32(h + n + 4u, data_bytes);
    return (fwrite(h, 1u, n + 8u, f) == n + 8u) ? 0 : -1;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <input.takx> <output.wav>\n", argv[0]);
        return 2;
    }
    FILE *in = fopen(argv[1], "rb");
    if (!in) {
        perror("fopen input");
        return 1;
    }
    takx_decoder_callbacks cb = {file_read_cb, file_seek_cb, in};
    takx_decoder *dec = NULL;
    takx_status st = takx_decoder_open(&cb, NULL, &dec);
    if (st != TAKX_OK) {
        fprintf(stderr, "takx_decoder_open failed: %s\n", takx_status_string(st));
        fclose(in);
        return 1;
    }
    takx_stream_info info;
    takx_decoder_get_info(dec, &info);
    uint64_t data_bytes64 = info.total_samples * (uint64_t)info.bytes_per_frame;
    if (data_bytes64 > 0xFFFFFFFFULL - 80ULL) {
        fprintf(stderr, "Output exceeds 32-bit RIFF WAV limit\n");
        takx_decoder_close(dec);
        fclose(in);
        return 1;
    }
    FILE *out = fopen(argv[2], "wb");
    uint8_t *buf = (uint8_t *)malloc((size_t)4096u * info.bytes_per_frame);
    if (!out || !buf || write_wav_header(out, &info, (uint32_t)data_bytes64) != 0) {
        fprintf(stderr, "Failed preparing output WAV\n");
        free(buf);
        if (out) fclose(out);
        takx_decoder_close(dec);
        fclose(in);
        return 1;
    }
    for (;;) {
        size_t got = 0u;
        st = takx_decoder_read_frames(dec, buf, 4096u, &got);
        if (st != TAKX_OK || (got > 0u && fwrite(buf, info.bytes_per_frame, got, out) != got)) {
            fprintf(stderr, "Decode/write failed: %s\n", takx_status_string(st));
            st = (st == TAKX_OK) ? TAKX_ERR_IO : st;
            break;
        }
        if (got == 0u) break;
    }
    if (st == TAKX_OK && (data_bytes64 & 1ULL) != 0ULL && fputc(0, out) == EOF) st = TAKX_ERR_IO;
    int rc = (st == TAKX_OK && fclose(out) == 0) ? 0 : 1;
    free(buf);
    takx_decoder_close(dec);
    fclose(in);
    return rc;
}
