/*
 * Copyright (c) The LiTS Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief LiTS encoder
 *
 * The encoding decisions (packed groups, RLE, block splitting) are identical to the Rust
 * reference implementation, so that both create the same bytes for the same input. Without
 * LITS_PACKING, the output is the same as with packing disabled in the reference implementation.
 *
 * All signed values (timestamps, deltas) are handled as 64-bit two's complement bit patterns
 * in unsigned integers, so that the wrap-around arithmetic is well-defined.
 */

#include <errno.h>
#include <string.h>

#include "lits/lits.h"

#define TAG_RLE        0x00
#define TAG_TIME       0x40
#define TAG_TIME_VALUE 0x60
#define TAG_INT        0x80
#define TAG_PACKED     0xC0
#define MISSING        0xFF

/**
 * @name Number of varint payload bits in the tag byte
 * @{
 */
#define RLE_BITS   5
#define TIME_BITS  4
#define INT_BITS   5
#define PLAIN_BITS 7
/** @} */

#define MAX_VARINT_LEN   10
#define MAX_PACKED_WIDTH 63

#define EXT_END      0x00
#define EXT_CHANNELS 0x01

#define NAN_F32 0x7FC00000u
#define NAN_F64 0x7FF8000000000000ull

/** Encoded value (signed values are stored as two's complement bit patterns) */
struct lits_slot
{
    uint64_t dd;       /**< delta-of-delta of the timestamp (first channel only) */
    uint64_t delta;    /**< delta of a valid integer value */
    bool has_delta;    /**< valid integer value, which can be stored in a packed group */
    uint8_t len;       /**< length of the encoded value, 0 if unchanged */
    uint8_t bytes[10]; /**< encoded value */
};

static uint64_t zigzag(uint64_t n) { return (n << 1) ^ (0 - (n >> 63)); }

static unsigned int leading_zeros(uint64_t v)
{
    unsigned int n = 0;

    if (v == 0) {
        return 64;
    }
    while (!(v & (1ull << 63))) {
        v <<= 1;
        n++;
    }
    return n;
}

static unsigned int trailing_zeros(uint64_t v)
{
    unsigned int n = 0;

    if (v == 0) {
        return 64;
    }
    while (!(v & 1)) {
        v >>= 1;
        n++;
    }
    return n;
}

/** Number of bytes of a varint with `bits` payload bits in the tag byte */
static size_t varint_len(unsigned int bits, uint64_t value)
{
    size_t len = 1;

    for (value >>= bits; value != 0; value >>= 7) {
        len++;
    }
    return len;
}

/**
 * Writes a varint, where the first `bits` bits are stored in the tag byte and the continuation
 * bit is the next higher bit
 */
static size_t write_tagged(uint8_t *out, uint8_t tag, unsigned int bits, uint64_t value)
{
    uint64_t rest = value >> bits;
    size_t len = 0;

    out[len] = (uint8_t)(tag | (value & ((1u << bits) - 1)));
    if (rest != 0) {
        out[len] |= (uint8_t)(1u << bits);
    }
    len++;
    while (rest != 0) {
        out[len] = (uint8_t)(rest & 0x7F);
        rest >>= 7;
        if (rest != 0) {
            out[len] |= 0x80;
        }
        len++;
    }
    return len;
}

static void put(struct lits_encoder *enc, const uint8_t *data, size_t len)
{
    /* can't happen, as the space is checked before a sample is added */
    if (enc->len + len > enc->size) {
        enc->len = enc->size + 1;
        return;
    }
    memcpy(&enc->buf[enc->len], data, len);
    enc->len += len;
}

static void put_tagged(struct lits_encoder *enc, uint8_t tag, unsigned int bits, uint64_t value)
{
    uint8_t tmp[MAX_VARINT_LEN];

    put(enc, tmp, write_tagged(tmp, tag, bits, value));
}

static bool is_bits(uint8_t format)
{
    return format >= LITS_FMT_BITS8 && format <= LITS_FMT_BITS64;
}

/** Unsigned or signed integer without scaling (LITS_FMT_U* and LITS_FMT_I*) */
static bool is_fixed_int(uint8_t format) { return format <= LITS_FMT_I64; }

/** Scaled integers, fixed-width integers and booleans are delta encoded */
static bool is_integer(uint8_t format)
{
    return (format & 0xC0) != 0 || is_fixed_int(format) || format == LITS_FMT_BOOL;
}

/** Size in bytes of fixed-width integers and bit fields (the two lowest bits of the code) */
static unsigned int fixed_size(uint8_t format) { return 1u << (format & 0x03); }

/** Sign-extends the lower `bits` bits of `x` */
static uint64_t sign_extend(uint64_t x, unsigned int bits)
{
    if (bits >= 64) {
        return x;
    }
    uint64_t mask = (1ull << bits) - 1;

    return (x & (1ull << (bits - 1))) ? x | ~mask : x & mask;
}

static bool has_extensions(const struct lits_encoder *enc)
{
    return enc->config->channels != 1 || (enc->include_metadata && enc->config->metadata_count > 0);
}

static size_t header_len(const struct lits_encoder *enc, uint64_t start_time)
{
    const struct lits_config *cfg = enc->config;
    size_t len = 3 + varint_len(PLAIN_BITS, start_time);

    if (has_extensions(enc)) {
        if (cfg->channels != 1) {
            len += 2 + varint_len(PLAIN_BITS, cfg->channels);
        }
        if (enc->include_metadata) {
            for (size_t i = 0; i < cfg->metadata_count; i++) {
                len += 1 + varint_len(PLAIN_BITS, cfg->metadata[i].len) + cfg->metadata[i].len;
            }
        }
        len++;
    }
    return len;
}

static void write_header(struct lits_encoder *enc)
{
    const struct lits_config *cfg = enc->config;
    bool ext = has_extensions(enc);
    uint8_t fixed[3] = {
        (uint8_t)(LITS_VERSION << 5 | cfg->time_unit),
        (uint8_t)((cfg->time_zone << 1) | ext),
        cfg->value_format,
    };

    put(enc, fixed, sizeof(fixed));
    put_tagged(enc, 0, PLAIN_BITS, enc->start_time);
    if (!ext) {
        return;
    }
    if (cfg->channels != 1) {
        uint8_t value[MAX_VARINT_LEN];
        uint8_t type = EXT_CHANNELS;
        size_t len = write_tagged(value, 0, PLAIN_BITS, cfg->channels);

        put(enc, &type, 1);
        put_tagged(enc, 0, PLAIN_BITS, len);
        put(enc, value, len);
    }
    if (enc->include_metadata) {
        for (size_t i = 0; i < cfg->metadata_count; i++) {
            const struct lits_extension *m = &cfg->metadata[i];

            put(enc, &m->type, 1);
            put_tagged(enc, 0, PLAIN_BITS, m->len);
            put(enc, m->value, m->len);
        }
    }
    uint8_t end = EXT_END;

    put(enc, &end, 1);
}

static size_t rle_len(uint64_t rle) { return rle > 0 ? varint_len(RLE_BITS, rle) : 0; }

#if LITS_PACKING
/** Delta-of-delta of the timestamp of a queued value (only the first one can be non-zero) */
static uint64_t queued_dd(const struct lits_encoder *enc, uint8_t i)
{
    return i == 0 ? enc->queue_dd : 0;
}

/** Length of a queued value if it is stored individually, 0 if unchanged */
static size_t queued_len(const struct lits_encoder *enc, uint8_t i)
{
    return (enc->queue_changed >> i) & 1 ? varint_len(INT_BITS, zigzag(enc->queue[i])) : 0;
}
#endif /* LITS_PACKING */

/** Exact size of the block if it was finished now */
static size_t finish_len(const struct lits_encoder *enc)
{
    size_t len = enc->len;
    uint64_t rle = enc->rle;

#if LITS_PACKING
    /* pending values are written individually when the block is finished */
    for (uint8_t i = 0; i < enc->queue_len; i++) {
        uint64_t dd = queued_dd(enc, i);
        size_t value_len = queued_len(enc, i);

        if (value_len == 0 && dd == 0) {
            rle++;
            continue;
        }
        len += rle_len(rle);
        rle = 0;
        if (dd != 0) {
            len += varint_len(TIME_BITS, zigzag(dd));
        }
        len += value_len;
    }
#endif
    return len + rle_len(rle);
}

/** Encodes the XOR of two values with `size` bytes (floats or bit fields) */
static uint8_t encode_xor(uint8_t *out, uint64_t xor, unsigned int size)
{
    if (xor == 0) {
        /* no remaining bytes, only used for bit fields after a missing value */
        out[0] = (uint8_t)(0x80 | size);
        return 1;
    }
    unsigned int leading = (leading_zeros(xor) - (64 - 8 * size)) / 8;
    unsigned int trailing = trailing_zeros(xor) / 8;
    unsigned int n = size - leading - trailing;
    uint64_t x = xor >> (8 * trailing);

    out[0] = (uint8_t)(0x80 | leading << 4 | trailing);
    for (unsigned int i = 0; i < n; i++) {
        out[1 + i] = (uint8_t)x;
        x >>= 8;
    }
    return (uint8_t)(1 + n);
}

static void make_slot(const struct lits_encoder *enc, struct lits_channel *ch,
                      const struct lits_value *v, uint64_t dd, struct lits_slot *s)
{
    uint8_t format = enc->config->value_format;

    s->dd = dd;
    s->len = 0;
    s->has_delta = false;

    if (is_integer(format)) {
        if (v->missing) {
            if (!ch->missing) {
                ch->missing = true;
                s->bytes[0] = MISSING;
                s->len = 1;
            }
            return;
        }
        uint64_t value = format == LITS_FMT_BOOL ? (uint64_t)v->b : (uint64_t)v->i;
        uint64_t delta = value - ch->value;

        if (is_fixed_int(format)) {
            /* modulo 2^bits, so that wrapping counters give small deltas */
            value = format <= LITS_FMT_U64 ? v->u : (uint64_t)v->i;
            delta = sign_extend(value - ch->value, 8 * fixed_size(format));
        }

        /* delta 0 after a missing value is stored explicitly */
        if (delta != 0 || ch->missing) {
            s->len = (uint8_t)write_tagged(s->bytes, TAG_INT, INT_BITS, zigzag(delta));
        }
        ch->value = value;
        ch->missing = false;
        s->delta = delta;
        s->has_delta = true;
        return;
    }

    if (is_bits(format)) {
        if (v->missing) {
            if (!ch->missing) {
                ch->missing = true;
                s->bytes[0] = MISSING;
                s->len = 1;
            }
            return;
        }
        uint64_t xor = v->u ^ ch->value;

        /* XOR of 0 after a missing value is stored explicitly */
        if (xor != 0 || ch->missing) {
            s->len = encode_xor(s->bytes, xor, fixed_size(format));
        }
        ch->value = v->u;
        ch->missing = false;
        return;
    }

    uint64_t bits;
    unsigned int size;

    if (format == LITS_FMT_FLOAT) {
        uint32_t b32 = NAN_F32;

        if (!v->missing && v->f == v->f) {
            memcpy(&b32, &v->f, sizeof(b32));
        }
        bits = b32;
        size = 4;
    }
    else {
        bits = NAN_F64;
        if (!v->missing && v->d == v->d) {
            memcpy(&bits, &v->d, sizeof(bits));
        }
        size = 8;
    }
    uint64_t xor = bits ^ ch->value;

    ch->value = bits;
    if (xor != 0) {
        s->len = encode_xor(s->bytes, xor, size);
    }
}

/**
 * Returns an upper bound for the number of bytes the sample adds to the size of the finished
 * block: the timestamp tag (if the interval changes) and the length of each value stored
 * individually, but at least 1 byte per value (for a new or longer RLE count). Packed groups are
 * only used if they need less space than the individual values.
 */
static size_t sample_len_bound(const struct lits_encoder *enc, uint64_t time,
                               const struct lits_value *values)
{
    uint64_t dd = 0;
    size_t len = 0;

    if (enc->started) {
        uint64_t t = time - enc->start_time;

        dd = t - enc->prev_t - enc->prev_d;
    }
    if (dd != 0) {
        len += varint_len(TIME_BITS, zigzag(dd));
    }
    for (uint16_t i = 0; i < enc->config->channels; i++) {
        /* encode with a copy of the channel state, so that the state is not changed */
        struct lits_channel ch = enc->channel_state[i];
        struct lits_slot slot;

        make_slot(enc, &ch, &values[i], 0, &slot);
        len += slot.len > 0 ? slot.len : 1;
    }
    return len;
}

/**
 * Returns true if the sample is guaranteed to fit into the block: exact current size plus an
 * upper bound for the sample
 */
static bool has_room(const struct lits_encoder *enc, uint64_t time, const struct lits_value *values)
{
    size_t current = enc->started ? finish_len(enc) : header_len(enc, time);

    return current + sample_len_bound(enc, time, values) <= enc->size;
}

static void flush_rle(struct lits_encoder *enc)
{
    if (enc->rle > 0) {
        put_tagged(enc, TAG_RLE, RLE_BITS, enc->rle);
        enc->rle = 0;
    }
}

static void write_single(struct lits_encoder *enc, const struct lits_slot *s)
{
    if (s->len == 0 && s->dd == 0) {
        enc->rle++;
        return;
    }
    flush_rle(enc);
    if (s->dd != 0) {
        put_tagged(enc, s->len == 0 ? TAG_TIME : TAG_TIME_VALUE, TIME_BITS, zigzag(s->dd));
    }
    put(enc, s->bytes, s->len);
}

#if LITS_PACKING
/** Writes a queued value individually (without removing it from the queue) */
static void write_queued(struct lits_encoder *enc, uint8_t i)
{
    struct lits_slot s = { .dd = queued_dd(enc, i) };

    if (queued_len(enc, i) > 0) {
        s.len = (uint8_t)write_tagged(s.bytes, TAG_INT, INT_BITS, zigzag(enc->queue[i]));
    }
    write_single(enc, &s);
}

static void flush_queue(struct lits_encoder *enc)
{
    for (uint8_t i = 0; i < enc->queue_len; i++) {
        write_queued(enc, i);
    }
    enc->queue_len = 0;
}

/**
 * Returns the bit width if packing the queued values needs less space than writing them
 * individually, otherwise 0
 */
static unsigned int packing_width(const struct lits_encoder *enc)
{
    uint64_t max = 0;
    unsigned int width;
    size_t single = 0;
    bool in_run = enc->rle > 0;

    for (uint8_t i = 0; i < enc->queue_len; i++) {
        uint64_t z = zigzag(enc->queue[i]);

        if (z > max) {
            max = z;
        }
    }
    width = 64 - leading_zeros(max);
    if (width == 0) {
        width = 1;
    }
    if (width > MAX_PACKED_WIDTH) {
        return 0;
    }

    /* the timestamp tag has the same size in both cases, so it is not considered */
    for (uint8_t i = 0; i < enc->queue_len; i++) {
        size_t value_len = queued_len(enc, i);

        if (value_len == 0) {
            if (queued_dd(enc, i) != 0) {
                in_run = false;
            }
            else if (!in_run) {
                single++;
                in_run = true;
            }
        }
        else {
            single += value_len;
            in_run = false;
        }
    }
    return 1 + width < single ? width : 0;
}

static void write_packed(struct lits_encoder *enc, unsigned int width)
{
    uint8_t tag = (uint8_t)(TAG_PACKED | (width - 1));
    uint8_t cur = 0;
    unsigned int bits = 0;

    flush_rle(enc);
    if (enc->queue_dd != 0) {
        put_tagged(enc, TAG_TIME_VALUE, TIME_BITS, zigzag(enc->queue_dd));
    }
    put(enc, &tag, 1);

    /* least significant bit first */
    for (uint8_t i = 0; i < enc->queue_len; i++) {
        uint64_t z = zigzag(enc->queue[i]);
        unsigned int remaining = width;

        while (remaining > 0) {
            unsigned int take = 8 - bits < remaining ? 8 - bits : remaining;

            cur |= (uint8_t)((z & ((1u << take) - 1)) << bits);
            z >>= take;
            bits += take;
            remaining -= take;
            if (bits == 8) {
                put(enc, &cur, 1);
                cur = 0;
                bits = 0;
            }
        }
    }
    enc->queue_len = 0;
}

static void emit(struct lits_encoder *enc, const struct lits_slot *s)
{
    if (!s->has_delta || s->dd != 0) {
        /* a group can only start with a timestamp change and can't contain missing values */
        flush_queue(enc);
    }
    if (!s->has_delta) {
        write_single(enc, s);
        return;
    }
    if (enc->queue_len == 0) {
        enc->queue_dd = s->dd;
        enc->queue_changed = 0;
    }
    if (s->len > 0) {
        enc->queue_changed |= (uint8_t)(1u << enc->queue_len);
    }
    enc->queue[enc->queue_len++] = s->delta;
    if (enc->queue_len == LITS_GROUP_SIZE) {
        unsigned int width = packing_width(enc);

        if (width > 0) {
            write_packed(enc, width);
        }
        else {
            write_queued(enc, 0);
            enc->queue_dd = 0;
            enc->queue_changed >>= 1;
            memmove(&enc->queue[0], &enc->queue[1], (LITS_GROUP_SIZE - 1) * sizeof(enc->queue[0]));
            enc->queue_len--;
        }
    }
}

#else

static void flush_queue(struct lits_encoder *enc) { (void)enc; }

static void emit(struct lits_encoder *enc, const struct lits_slot *s) { write_single(enc, s); }
#endif /* LITS_PACKING */

static bool valid_config(const struct lits_config *cfg)
{
    uint8_t f = cfg->value_format;

    if (cfg->channels == 0 || cfg->time_unit > LITS_TIME_YEAR || cfg->time_zone > 0x7F) {
        return false;
    }
    /* exponent 0 is not allowed for scaled integers */
    if (f == LITS_FMT_INT_BASE2(0) || f == LITS_FMT_INT_BASE10(0)) {
        return false;
    }
    if (!is_integer(f) && !is_bits(f) && f != LITS_FMT_FLOAT && f != LITS_FMT_DOUBLE) {
        return false;
    }
    for (size_t i = 0; i < cfg->metadata_count; i++) {
        uint8_t type = cfg->metadata[i].type;

        /* only ancillary extensions */
        if ((type & 0x40) == 0) {
            return false;
        }
    }
    return cfg->metadata_count == 0 || cfg->metadata != NULL;
}

int lits_encoder_init(struct lits_encoder *enc, const struct lits_config *config,
                      struct lits_channel *channel_state, uint8_t *buf, size_t size)
{
    if (enc == NULL || config == NULL || channel_state == NULL || buf == NULL
        || !valid_config(config))
    {
        return -EINVAL;
    }
    enc->config = config;
    enc->channel_state = channel_state;
    enc->buf = buf;
    enc->size = size;
    enc->has_last = false;
    enc->last_time = 0;
    lits_encoder_reset(enc);
    /* the metadata is always stored in the first block */
    enc->include_metadata = true;
    return 0;
}

void lits_encoder_reset(struct lits_encoder *enc)
{
    enc->len = 0;
    enc->started = false;
    enc->include_metadata = enc->config->repeat_metadata;
    enc->start_time = 0;
    enc->prev_t = 0;
    enc->prev_d = 0;
    enc->rle = 0;
#if LITS_PACKING
    enc->queue_len = 0;
#endif
    for (uint16_t i = 0; i < enc->config->channels; i++) {
        enc->channel_state[i].value = 0;
        enc->channel_state[i].missing = false;
    }
}

int lits_encoder_add(struct lits_encoder *enc, uint64_t time, const struct lits_value *values)
{
    uint8_t format = enc->config->value_format;

    /* values have to fit into fixed-width formats */
    if ((is_bits(format) || is_fixed_int(format)) && fixed_size(format) < 8) {
        unsigned int bits = 8 * fixed_size(format);
        bool is_signed = format >= LITS_FMT_I8 && format <= LITS_FMT_I64;

        for (uint16_t i = 0; i < enc->config->channels; i++) {
            const struct lits_value *v = &values[i];

            if (v->missing) {
                continue;
            }
            if (is_signed ? sign_extend((uint64_t)v->i, bits) != (uint64_t)v->i : v->u >> bits != 0)
            {
                return -ERANGE;
            }
        }
    }
    if (enc->has_last && time == enc->last_time) {
        return -EALREADY;
    }
    /* new block if the clock went backwards or the time can't be stored relative to the
     * start of the block (as signed 64-bit integer) */
    if (enc->started && (time < enc->last_time || time - enc->start_time > INT64_MAX)) {
        return -ENOSPC;
    }
    if (!has_room(enc, time, values)) {
        return enc->started ? -ENOSPC : -ENOMEM;
    }
    if (!enc->started) {
        enc->started = true;
        enc->start_time = time;
        write_header(enc);
    }
    enc->last_time = time;
    enc->has_last = true;

    uint64_t t = time - enc->start_time;
    uint64_t d = t - enc->prev_t;
    uint64_t dd = d - enc->prev_d;

    enc->prev_t = t;
    enc->prev_d = d;

    for (uint16_t i = 0; i < enc->config->channels; i++) {
        struct lits_slot slot;

        make_slot(enc, &enc->channel_state[i], &values[i], i == 0 ? dd : 0, &slot);
        emit(enc, &slot);
    }
    return 0;
}

size_t lits_encoder_size(const struct lits_encoder *enc)
{
    return enc->started ? finish_len(enc) : 0;
}

size_t lits_encoder_written(const struct lits_encoder *enc) { return enc->len; }

size_t lits_encoder_finish(struct lits_encoder *enc)
{
    if (!enc->started) {
        return 0;
    }
    flush_queue(enc);
    flush_rle(enc);
    return enc->len <= enc->size ? enc->len : 0;
}

uint32_t lits_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;

    while (len--) {
        crc ^= *data++;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0 - (crc & 1)));
        }
    }
    return ~crc;
}

void lits_block_trailer(const uint8_t *block, size_t len, uint8_t trailer[LITS_TRAILER_LEN])
{
    uint32_t crc = lits_crc32(block, len);

    trailer[0] = 0x00;
    for (int i = 0; i < 4; i++) {
        trailer[1 + i] = (uint8_t)(crc >> (8 * i));
    }
}
