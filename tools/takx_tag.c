/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 mkduncan
 * Lossless .takx tag reader/editor built strictly on include/takx/takx.h (no audio re-encoding).
 */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS 1
#define WIN32_LEAN_AND_MEAN 1
#include <windows.h>
#else
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <unistd.h>
#endif

#include "takx/takx.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *key;
    char *value;
} owned_tag;

typedef struct {
    owned_tag *items;
    size_t count;
    size_t cap;
} tag_list;

static char *dup_str_n(const char *s, size_t n) {
    char *out = (char *)malloc(n + 1u);
    if (!out) return NULL;
    if (n > 0u) memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static void tag_list_free(tag_list *tl) {
    for (size_t i = 0u; i < tl->count; ++i) {
        free(tl->items[i].key);
        free(tl->items[i].value);
    }
    free(tl->items);
    tl->items = NULL;
    tl->count = 0u;
    tl->cap = 0u;
}

static int tag_list_set(tag_list *tl, const char *key, size_t klen, const char *val, size_t vlen) {
    for (size_t i = 0u; i < tl->count; ++i) {
        if (strlen(tl->items[i].key) == klen && memcmp(tl->items[i].key, key, klen) == 0) {
            char *nv = dup_str_n(val, vlen);
            if (!nv) return -1;
            free(tl->items[i].value);
            tl->items[i].value = nv;
            return 0;
        }
    }
    if (tl->count == tl->cap) {
        size_t ncap = (tl->cap == 0u) ? 16u : (tl->cap * 2u);
        owned_tag *ni = (owned_tag *)realloc(tl->items, ncap * sizeof(owned_tag));
        if (!ni) return -1;
        tl->items = ni;
        tl->cap = ncap;
    }
    char *nk = dup_str_n(key, klen);
    char *nv = dup_str_n(val, vlen);
    if (!nk || !nv) {
        free(nk);
        free(nv);
        return -1;
    }
    tl->items[tl->count].key = nk;
    tl->items[tl->count].value = nv;
    tl->count++;
    return 0;
}

static void tag_list_remove(tag_list *tl, const char *key) {
    for (size_t i = 0u; i < tl->count; ++i) {
        if (strcmp(tl->items[i].key, key) == 0) {
            free(tl->items[i].key);
            free(tl->items[i].value);
            if (i + 1u < tl->count) {
                memmove(&tl->items[i], &tl->items[i + 1u], (tl->count - i - 1u) * sizeof(owned_tag));
            }
            tl->count--;
            return;
        }
    }
}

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

static int64_t file_write_cb(void *ud, const void *src, size_t bytes) {
    FILE *f = (FILE *)ud;
    size_t n = fwrite(src, 1u, bytes, f);
    if (n != bytes) return -1;
    return (int64_t)n;
}

static int replace_file(const char *tmp_path, const char *dst_path) {
#if defined(_WIN32)
    return MoveFileExA(tmp_path, dst_path, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(tmp_path, dst_path);
#endif
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s <file.takx>                                    List all tags (KEY=VALUE)\n"
            "  %s --get KEY <file.takx>                          Print one tag value\n"
            "  %s [-o OUT | -i] [--clear] [--set K=V]...         Rewrite tags without re-encoding\n"
            "     [--remove K]... <file.takx>\n",
            prog, prog, prog);
}

int main(int argc, char **argv) {
    const char *get_key = NULL;
    const char *out_path = NULL;
    const char *in_path = NULL;
    int in_place = 0;
    int clear_tags = 0;
    int do_edit = 0;

    typedef struct {
        int is_remove;
        const char *arg;
    } edit_op;
    edit_op *ops = (edit_op *)calloc((size_t)(argc > 0 ? argc : 1), sizeof(edit_op));
    size_t op_count = 0u;
    if (!ops) return 1;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            free(ops);
            return 0;
        } else if (strcmp(argv[i], "--get") == 0 && i + 1 < argc) {
            get_key = argv[++i];
        } else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) && i + 1 < argc) {
            out_path = argv[++i];
            do_edit = 1;
        } else if (strcmp(argv[i], "-i") == 0 || strcmp(argv[i], "--in-place") == 0) {
            in_place = 1;
        } else if (strcmp(argv[i], "--clear") == 0) {
            clear_tags = 1;
            do_edit = 1;
        } else if (strcmp(argv[i], "--set") == 0 && i + 1 < argc) {
            ops[op_count].is_remove = 0;
            ops[op_count].arg = argv[++i];
            op_count++;
            do_edit = 1;
        } else if (strcmp(argv[i], "--remove") == 0 && i + 1 < argc) {
            ops[op_count].is_remove = 1;
            ops[op_count].arg = argv[++i];
            op_count++;
            do_edit = 1;
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "Unknown or incomplete option: %s\n", argv[i]);
            usage(argv[0]);
            free(ops);
            return 2;
        } else if (!in_path) {
            in_path = argv[i];
        } else {
            fprintf(stderr, "Unexpected positional argument: %s\n", argv[i]);
            usage(argv[0]);
            free(ops);
            return 2;
        }
    }

    if (!in_path || (get_key && do_edit) || (in_place && out_path)) {
        usage(argv[0]);
        free(ops);
        return 2;
    }
    if (do_edit && !out_path && !in_place) {
        in_place = 1;
    }

    tag_list tl = {NULL, 0u, 0u};
    int rc = 1;

    {
        FILE *fin = fopen(in_path, "rb");
        if (!fin) {
            perror("fopen input");
            goto cleanup;
        }
        takx_decoder_callbacks dcb = {file_read_cb, file_seek_cb, fin};
        takx_decoder *dec = NULL;
        takx_status st = takx_decoder_open(&dcb, NULL, &dec);
        uint64_t trailing = 0u;
        if (st == TAKX_OK && do_edit && takx_decoder_get_trailing_bytes(dec, &trailing) == TAKX_OK && trailing > 0u) {
            fprintf(stderr, "%s: tags not changed: %llu byte(s) follow the end of the TAK-X stream and would be lost\n",
                    in_path, (unsigned long long)trailing);
            takx_decoder_close(dec);
            fclose(fin);
            goto cleanup;
        }
        if (st != TAKX_OK && !(do_edit && clear_tags)) {
            fprintf(stderr, "takx_decoder_open failed: %s\n", takx_status_string(st));
            fclose(fin);
            goto cleanup;
        }
        if (get_key) {
            const char *val = NULL;
            size_t vlen = 0u;
            st = takx_decoder_find_tag(dec, get_key, &val, &vlen);
            if (st == TAKX_OK) {
                fwrite(val, 1u, vlen, stdout);
                fputc('\n', stdout);
                rc = 0;
            } else if (st == TAKX_ERR_OUT_OF_RANGE) {
                fprintf(stderr, "Tag not found: %s\n", get_key);
                rc = 1;
            } else {
                fprintf(stderr, "takx_decoder_find_tag failed: %s\n", takx_status_string(st));
                rc = 1;
            }
            takx_decoder_close(dec);
            fclose(fin);
            goto cleanup;
        }
        size_t n = (do_edit && clear_tags) ? 0u : takx_decoder_get_tag_count(dec);
        for (size_t i = 0u; i < n; ++i) {
            const char *k = NULL;
            const char *v = NULL;
            size_t kl = 0u;
            size_t vl = 0u;
            st = takx_decoder_get_tag(dec, i, &k, &kl, &v, &vl);
            if (st != TAKX_OK) {
                fprintf(stderr, "takx_decoder_get_tag failed: %s\n", takx_status_string(st));
                takx_decoder_close(dec);
                fclose(fin);
                goto cleanup;
            }
            if (!do_edit) {
                fwrite(k, 1u, kl, stdout);
                fputc('=', stdout);
                fwrite(v, 1u, vl, stdout);
                fputc('\n', stdout);
            } else if (tag_list_set(&tl, k, kl, v, vl) != 0) {
                fprintf(stderr, "Out of memory\n");
                takx_decoder_close(dec);
                fclose(fin);
                goto cleanup;
            }
        }
        takx_decoder_close(dec);
        fclose(fin);
        if (!do_edit) {
            rc = 0;
            goto cleanup;
        }
    }

    for (size_t i = 0u; i < op_count; ++i) {
        if (ops[i].is_remove) {
            tag_list_remove(&tl, ops[i].arg);
        } else {
            const char *eq = strchr(ops[i].arg, '=');
            if (!eq || eq == ops[i].arg) {
                fprintf(stderr, "Invalid --set argument (expected KEY=VALUE with non-empty KEY): %s\n", ops[i].arg);
                rc = 2;
                goto cleanup;
            }
            size_t kl = (size_t)(eq - ops[i].arg);
            const char *v = eq + 1;
            if (tag_list_set(&tl, ops[i].arg, kl, v, strlen(v)) != 0) {
                fprintf(stderr, "Out of memory\n");
                goto cleanup;
            }
        }
    }

    char *tmp_path = NULL;
    const char *write_path = out_path;
    if (in_place) {
        size_t need = strlen(in_path) + 32u;
        tmp_path = (char *)malloc(need);
        if (!tmp_path) goto cleanup;
#if defined(_WIN32)
        unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
        unsigned long pid = (unsigned long)getpid();
#endif
        snprintf(tmp_path, need, "%s.takxtag.%lu.tmp", in_path, pid);
        write_path = tmp_path;
    }

    takx_tag_entry *entries = NULL;
    if (tl.count > 0u) {
        entries = (takx_tag_entry *)calloc(tl.count, sizeof(takx_tag_entry));
        if (!entries) {
            free(tmp_path);
            goto cleanup;
        }
        for (size_t i = 0u; i < tl.count; ++i) {
            entries[i].key = tl.items[i].key;
            entries[i].value = tl.items[i].value;
        }
    }

    FILE *fin = fopen(in_path, "rb");
    if (!fin) {
        perror("fopen input");
        free(entries);
        free(tmp_path);
        goto cleanup;
    }
    FILE *fout = fopen(write_path, "wb");
    if (!fout) {
        perror("fopen output");
        fclose(fin);
        free(entries);
        free(tmp_path);
        goto cleanup;
    }

    takx_decoder_callbacks icb = {file_read_cb, NULL, fin};
    takx_encoder_callbacks ocb = {file_write_cb, NULL, fout};
    takx_status st = takx_rewrite_tags(&icb, &ocb, entries, tl.count);
    int close_ok = (fclose(fout) == 0);
    fclose(fin);
    free(entries);

    if (st != TAKX_OK || !close_ok) {
        fprintf(stderr, "takx_rewrite_tags failed: %s\n", (st != TAKX_OK) ? takx_status_string(st) : "close error");
        if (tmp_path) remove(tmp_path);
        free(tmp_path);
        goto cleanup;
    }

    if (tmp_path) {
        if (replace_file(tmp_path, in_path) != 0) {
            perror("replace file");
            remove(tmp_path);
            free(tmp_path);
            goto cleanup;
        }
        free(tmp_path);
    }

    rc = 0;

cleanup:
    tag_list_free(&tl);
    free(ops);
    return rc;
}
