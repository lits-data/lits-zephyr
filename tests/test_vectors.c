/*
 * Copyright (c) The LiTS Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Test of the encoder with the test vectors
 *
 * Encodes the samples of the test vectors (see vectors/README.md) and
 * compares the blocks and files byte by byte with the output of the Rust implementation.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lits/lits.h"

#define MAX_METADATA 8
#define MAX_BLOCKS   256

struct buffer
{
    uint8_t *data;
    size_t len;
};

struct vector
{
    const char *path;
    struct lits_config config;
    struct lits_extension metadata[MAX_METADATA];
    struct buffer metadata_values[MAX_METADATA];
    size_t max_block_size;

    struct lits_encoder enc;
    struct lits_channel *channel_state;
    struct lits_value *values;
    uint8_t *buf;
    bool initialized;
    /** timestamp of the previous sample */
    uint64_t last_time;
    bool has_last;

    /** blocks, plain data and file created by the encoder */
    struct buffer blocks[MAX_BLOCKS];
    size_t block_count;
    struct buffer message;
    struct buffer file;
    /** copy of the bytes reported as written by the encoder for the current block */
    struct buffer written;
    size_t expected_blocks;
    int errors;
};

static void fail(struct vector *v, int line, const char *msg)
{
    fprintf(stderr, "%s:%d: %s\n", v->path, line, msg);
    v->errors++;
}

static void append(struct buffer *b, const uint8_t *data, size_t len)
{
    b->data = realloc(b->data, b->len + len);
    if (b->data == NULL) {
        perror("realloc");
        exit(2);
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
}

static int parse_hex(const char *s, struct buffer *out)
{
    size_t n = strlen(s);

    out->len = 0;
    if (n % 2 != 0) {
        return -1;
    }
    out->data = realloc(out->data, n / 2 + 1);
    for (size_t i = 0; i < n; i += 2) {
        char byte[3] = { s[i], s[i + 1], 0 };
        char *end;

        out->data[out->len++] = (uint8_t)strtoul(byte, &end, 16);
        if (*end != 0) {
            return -1;
        }
    }
    return 0;
}

static void finish_block(struct vector *v)
{
    size_t expected_len = lits_encoder_size(&v->enc);
    size_t len = lits_encoder_finish(&v->enc);
    uint8_t trailer[LITS_TRAILER_LEN];

    if (len != expected_len) {
        fail(v, 0, "lits_encoder_size doesn't match the length of the finished block");
    }
    if (len < v->written.len
        || (v->written.len > 0 && memcmp(v->buf, v->written.data, v->written.len) != 0))
    {
        fail(v, 0, "written bytes changed when finishing the block");
    }
    v->written.len = 0;
    if (len == 0) {
        return;
    }
    if (v->block_count == MAX_BLOCKS) {
        fail(v, 0, "too many blocks");
        return;
    }
    v->blocks[v->block_count] = (struct buffer){ 0 };
    append(&v->blocks[v->block_count], v->buf, len);
    v->block_count++;

    lits_block_trailer(v->buf, len, trailer);
    if (v->message.len > 0) {
        append(&v->message, trailer, 1); /* end of block marker between blocks */
    }
    append(&v->message, v->buf, len);
    append(&v->file, v->buf, len);
    append(&v->file, trailer, sizeof(trailer));
    lits_encoder_reset(&v->enc);
}

/** Checks that the bytes reported as written are final and stores them for the next check */
static void check_written(struct vector *v, int line)
{
    size_t written = lits_encoder_written(&v->enc);

    if (written < v->written.len || written > lits_encoder_size(&v->enc)
        || (v->written.len > 0 && memcmp(v->buf, v->written.data, v->written.len) != 0))
    {
        fail(v, line, "written bytes changed or exceed the size of the block");
    }
    v->written.len = 0;
    if (written > 0) {
        append(&v->written, v->buf, written);
    }
}

static void init_encoder(struct vector *v, int line)
{
    size_t n = v->config.channels;

    v->config.metadata = v->metadata;
    v->channel_state = calloc(n, sizeof(*v->channel_state));
    v->values = calloc(n, sizeof(*v->values));
    v->buf = malloc(v->max_block_size);
    if (lits_encoder_init(&v->enc, &v->config, v->channel_state, v->buf, v->max_block_size) != 0) {
        fail(v, line, "invalid configuration");
        return;
    }
    append(&v->file, (const uint8_t *)LITS_MAGIC, LITS_MAGIC_LEN);
    v->initialized = true;
}

static int parse_value(const char *token, uint8_t format, struct lits_value *value)
{
    char *end;

    memset(value, 0, sizeof(*value));
    if (strcmp(token, "-") == 0) {
        value->missing = true;
        return 0;
    }
    if (format == LITS_FMT_FLOAT) {
        uint32_t bits = (uint32_t)strtoul(token, &end, 16);

        memcpy(&value->f, &bits, sizeof(bits));
    }
    else if (format == LITS_FMT_DOUBLE) {
        uint64_t bits = strtoull(token, &end, 16);

        memcpy(&value->d, &bits, sizeof(bits));
    }
    else if (format >= LITS_FMT_BITS8 && format <= LITS_FMT_BITS64) {
        value->u = strtoull(token, &end, 16);
    }
    else if (format <= LITS_FMT_U64) {
        value->u = strtoull(token, &end, 10);
    }
    else if (format == LITS_FMT_BOOL) {
        value->b = strtol(token, &end, 10) != 0;
    }
    else {
        value->i = strtoll(token, &end, 10);
    }
    return *end == 0 ? 0 : -1;
}

static void add_sample(struct vector *v, char *args, int line)
{
    char *save;
    char *token = strtok_r(args, " ", &save);
    uint64_t time;
    int ret;

    if (!v->initialized) {
        init_encoder(v, line);
        if (!v->initialized) {
            return;
        }
    }
    time = strtoull(token, NULL, 10);
    for (uint16_t i = 0; i < v->config.channels; i++) {
        token = strtok_r(NULL, " ", &save);
        if (token == NULL || parse_value(token, v->config.value_format, &v->values[i]) != 0) {
            fail(v, line, "invalid value");
            return;
        }
    }

    ret = lits_encoder_add(&v->enc, time, v->values);
    if ((ret == -ETIME) != (v->has_last && time < v->last_time)) {
        fail(v, line, "-ETIME has to be returned if and only if the clock went backwards");
    }
    v->last_time = time;
    v->has_last = true;
    if (ret == -ENOSPC || ret == -ETIME) {
        finish_block(v);
        ret = lits_encoder_add(&v->enc, time, v->values);
    }
    /* samples with duplicate timestamps are discarded */
    if (ret < 0 && ret != -EALREADY) {
        fail(v, line, "encoder error");
        return;
    }
    check_written(v, line);
}

static void compare(struct vector *v, const struct buffer *actual, const struct buffer *expected,
                    int line, const char *what)
{
    size_t n = actual->len < expected->len ? actual->len : expected->len;

    for (size_t i = 0; i < n; i++) {
        if (actual->data[i] != expected->data[i]) {
            char msg[128];

            snprintf(msg, sizeof(msg), "%s differs at byte %zu: 0x%02x instead of 0x%02x", what, i,
                     actual->data[i], expected->data[i]);
            fail(v, line, msg);
            return;
        }
    }
    if (actual->len != expected->len) {
        char msg[128];

        snprintf(msg, sizeof(msg), "%s has %zu bytes instead of %zu", what, actual->len,
                 expected->len);
        fail(v, line, msg);
    }
}

static int run(const char *path)
{
    struct vector v = { .path = path };
    struct buffer expected = { 0 };
    FILE *f = fopen(path, "r");
    char *line = NULL;
    size_t cap = 0;
    int lineno = 0;

    if (f == NULL) {
        perror(path);
        return 1;
    }
    while (getline(&line, &cap, f) > 0) {
        char *args;

        lineno++;
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '#' || line[0] == 0) {
            continue;
        }
        args = strchr(line, ' ');
        if (args == NULL) {
            fail(&v, lineno, "invalid line");
            continue;
        }
        *args++ = 0;

        if (strcmp(line, "time_unit") == 0) {
            v.config.time_unit = (uint8_t)strtoul(args, NULL, 0);
        }
        else if (strcmp(line, "time_zone") == 0) {
            v.config.time_zone = (uint8_t)strtoul(args, NULL, 0);
        }
        else if (strcmp(line, "value_format") == 0) {
            v.config.value_format = (uint8_t)strtoul(args, NULL, 0);
            /* strings and binary data are not supported by the C encoder */
            if (v.config.value_format == 0x10 || v.config.value_format == 0x11) {
                printf("SKIP %s (strings and binary data not supported)\n", path);
                free(line);
                fclose(f);
                return 0;
            }
        }
        else if (strcmp(line, "channels") == 0) {
            v.config.channels = (uint16_t)strtoul(args, NULL, 0);
        }
        else if (strcmp(line, "max_block_size") == 0) {
            v.max_block_size = strtoul(args, NULL, 0);
        }
        else if (strcmp(line, "repeat_metadata") == 0) {
            v.config.repeat_metadata = strtoul(args, NULL, 0) != 0;
        }
        else if (strcmp(line, "metadata") == 0) {
            size_t i = v.config.metadata_count;
            char *value = strchr(args, ' ');

            if (i == MAX_METADATA || value == NULL) {
                fail(&v, lineno, "invalid metadata");
                continue;
            }
            *value++ = 0;
            v.metadata_values[i] = (struct buffer){ 0 };
            parse_hex(value, &v.metadata_values[i]);
            v.metadata[i] = (struct lits_extension){
                .type = (uint8_t)strtoul(args, NULL, 16),
                .value = v.metadata_values[i].data,
                .len = v.metadata_values[i].len,
            };
            v.config.metadata_count++;
        }
        else if (strcmp(line, "sample") == 0) {
            add_sample(&v, args, lineno);
        }
        else if (strcmp(line, "block") == 0) {
            if (v.expected_blocks == 0 && v.initialized) {
                finish_block(&v);
            }
            if (parse_hex(args, &expected) != 0) {
                fail(&v, lineno, "invalid hex");
            }
            else if (v.expected_blocks >= v.block_count) {
                fail(&v, lineno, "block missing in encoder output");
            }
            else {
                char what[32];

                snprintf(what, sizeof(what), "block %zu", v.expected_blocks);
                compare(&v, &v.blocks[v.expected_blocks], &expected, lineno, what);
            }
            v.expected_blocks++;
        }
        else if (strcmp(line, "message") == 0) {
            if (parse_hex(args, &expected) != 0) {
                fail(&v, lineno, "invalid hex");
            }
            else {
                compare(&v, &v.message, &expected, lineno, "message");
            }
        }
        else if (strcmp(line, "file") == 0) {
            if (v.expected_blocks != v.block_count) {
                fail(&v, lineno, "encoder created more blocks than expected");
            }
            if (parse_hex(args, &expected) != 0) {
                fail(&v, lineno, "invalid hex");
            }
            else {
                compare(&v, &v.file, &expected, lineno, "file");
            }
        }
        else {
            fail(&v, lineno, "unknown keyword");
        }
    }
    fclose(f);
    free(line);
    free(expected.data);

    printf("%s %s (%zu blocks)\n", v.errors == 0 ? "PASS" : "FAIL", path, v.block_count);

    for (size_t i = 0; i < v.block_count; i++) {
        free(v.blocks[i].data);
    }
    for (size_t i = 0; i < v.config.metadata_count; i++) {
        free(v.metadata_values[i].data);
    }
    free(v.message.data);
    free(v.file.data);
    free(v.written.data);
    free(v.channel_state);
    free(v.values);
    free(v.buf);
    return v.errors != 0;
}

int main(int argc, char **argv)
{
    int failed = 0;
    const char *check = "123456789";

    if (lits_crc32((const uint8_t *)check, strlen(check)) != 0xCBF43926u) {
        fprintf(stderr, "CRC-32 check value wrong\n");
        failed++;
    }
    for (int i = 1; i < argc; i++) {
        failed += run(argv[i]);
    }
    if (argc < 2) {
        fprintf(stderr, "usage: %s <test vector> ...\n", argv[0]);
        return 2;
    }
    printf("%d of %d test vectors failed\n", failed, argc - 1);
    return failed != 0;
}
