/*
 * Copyright (c) The LiTS Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief LiTS - Lightweight Time Series Format
 *
 * Encoder for embedded devices according to the LiTS format specification (see
 * https://lits-data.org).
 * The encoder writes one block into a buffer provided by the application and doesn't
 * allocate memory.
 *
 * Usage:
 *
 * @code{.c}
 * struct lits_encoder enc;
 * struct lits_channel channel_state[1];
 * uint8_t buf[256];
 *
 * lits_encoder_init(&enc, &config, channel_state, buf, sizeof(buf));
 * ...
 * ret = lits_encoder_add(&enc, time, values);
 * if (ret == -ENOSPC || ret == -ETIME) {
 *     size_t len = lits_encoder_finish(&enc);
 *     // block is full or the clock went backwards: send or store buf[0..len]
 *     lits_encoder_reset(&enc);
 *     ret = lits_encoder_add(&enc, time, values);
 * }
 * @endcode
 */

#ifndef LITS_LITS_H_
#define LITS_LITS_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Version of the format specification */
#define LITS_VERSION 1

/** Magic bytes at the beginning of checked data (files) */
#define LITS_MAGIC "LiTS"
/** Length of the magic bytes */
#define LITS_MAGIC_LEN 4

/** Size of the end of block marker and CRC appended to each block in checked data (files) */
#define LITS_TRAILER_LEN 5

/**
 * @name Time units (TimeUnit field)
 * @{
 */
#define LITS_TIME_SECONDS(n) ((uint8_t)(n)) /**< 10^-n seconds, n = 0 to 24 */
#define LITS_TIME_MINUTE     0x19
#define LITS_TIME_HOUR       0x1A
#define LITS_TIME_DAY        0x1B
#define LITS_TIME_WEEK       0x1C
#define LITS_TIME_MONTH      0x1D
#define LITS_TIME_YEAR       0x1E
/** @} */

/**
 * @name Time zone (TimeZone field)
 * @{
 */
/** Relative time (counted from the beginning of the measurement) */
#define LITS_TZ_RELATIVE 0x7F
/** -00:00 (UTC, local offset unknown) */
#define LITS_TZ_UNKNOWN 0x40
/**
 * UTC offset +hh:mm or -hh:mm, minutes in steps of 15 (e.g. LITS_TZ_OFFSET(-1, 5, 30) for
 * -05:30)
 */
#define LITS_TZ_OFFSET(sign, hours, minutes) \
    ((uint8_t)(((sign) < 0 ? 0x40 : 0) | (hours) << 2 | (minutes) / 15))
/** @} */

/**
 * @name Value formats (ValueFmt field)
 * @{
 */
#define LITS_FMT_U8     0x00
#define LITS_FMT_U16    0x01
#define LITS_FMT_U32    0x02
#define LITS_FMT_U64    0x03
#define LITS_FMT_I8     0x04
#define LITS_FMT_I16    0x05
#define LITS_FMT_I32    0x06
#define LITS_FMT_I64    0x07
#define LITS_FMT_BITS8  0x08
#define LITS_FMT_BITS16 0x09
#define LITS_FMT_BITS32 0x0A
#define LITS_FMT_BITS64 0x0B
#define LITS_FMT_BOOL   0x0C
#define LITS_FMT_FLOAT  0x0E
#define LITS_FMT_DOUBLE 0x0F
/** Integer scaled with 2^exp, exp = -64 to 63 (0 is not allowed, use LITS_FMT_I64 instead) */
#define LITS_FMT_INT_BASE2(exp) ((uint8_t)(0x80 | ((exp) & 0x7F)))
/** Integer scaled with 10^exp, exp = -32 to 31 (0 is not allowed, use LITS_FMT_I64 instead) */
#define LITS_FMT_INT_BASE10(exp) ((uint8_t)(0x40 | ((exp) & 0x3F)))
/** @} */

/**
 * @name Header extension types
 * @{
 */
#define LITS_EXT_DEVICE_ID      0x40
#define LITS_EXT_NAME           0x41
#define LITS_EXT_CHANNEL_NAMES  0x42
#define LITS_EXT_UNIT           0x43
#define LITS_EXT_TIME_ZONE_NAME 0x44
/** @} */

/** Ancillary header extension (metadata) */
struct lits_extension
{
    uint8_t type;         /**< extension type (LITS_EXT_*) */
    const uint8_t *value; /**< value of the extension */
    size_t len;           /**< length of the value in bytes */
};

/** Configuration of a time series (must remain valid while the encoder is used) */
struct lits_config
{
    uint8_t time_unit;    /**< LITS_TIME_* */
    uint8_t time_zone;    /**< LITS_TZ_* */
    uint8_t value_format; /**< LITS_FMT_* (strings are not supported) */
    uint16_t channels;    /**< number of values per sample (1 for a single value) */
    const struct lits_extension *metadata; /**< ancillary header extensions (metadata) */
    size_t metadata_count;                 /**< number of entries in metadata */
    /** Store the metadata in every block instead of the first block only */
    bool repeat_metadata;
};

/** Value of a channel */
struct lits_value
{
    bool missing; /**< missing value (the value itself is ignored) */
    union {
        int64_t i;  /**< scaled or signed integer (LITS_FMT_INT_*, LITS_FMT_I*) */
        bool b;     /**< LITS_FMT_BOOL */
        float f;    /**< LITS_FMT_FLOAT (NaN is stored as missing value) */
        double d;   /**< LITS_FMT_DOUBLE (NaN is stored as missing value) */
        uint64_t u; /**< unsigned integer or bit field (LITS_FMT_U*, LITS_FMT_BITS*) */
    };
};

/** Encoding state of a channel (one per channel, provided by the application) */
struct lits_channel
{
    uint64_t value; /**< integer value or bit pattern of floats and bit fields */
    bool missing;   /**< previous value was missing */
};

/**
 * Value waiting for the decision about bit-packing (signed values are stored as two's
 * complement bit patterns, private)
 */
struct lits_slot
{
    uint64_t dd;       /**< delta-of-delta of the timestamp (first channel only) */
    uint64_t delta;    /**< delta of a valid integer value */
    bool has_delta;    /**< valid integer value, which can be stored in a packed group */
    uint8_t len;       /**< length of the encoded value, 0 if unchanged */
    uint8_t bytes[10]; /**< encoded value */
};

/** Number of values in a packed group */
#define LITS_GROUP_SIZE 8

/** Encoder state (all fields are private) */
struct lits_encoder
{
    const struct lits_config *config;        /**< configuration of the time series */
    struct lits_channel *channel_state;      /**< state of each channel */
    uint8_t *buf;                            /**< buffer for the block */
    size_t size;                             /**< size of the buffer (maximum block size) */
    size_t len;                              /**< bytes written to the buffer */
    bool started;                            /**< header written, block contains samples */
    bool include_metadata;                   /**< store the metadata in the current block */
    bool has_last;                           /**< last_time is valid */
    uint64_t start_time;                     /**< StartTime of the current block */
    uint64_t last_time;                      /**< absolute timestamp of the previous sample */
    uint64_t prev_t;                         /**< previous relative timestamp */
    uint64_t prev_d;                         /**< previous time interval */
    uint64_t rle;                            /**< pending number of repetitions */
    struct lits_slot queue[LITS_GROUP_SIZE]; /**< values waiting for bit-packing */
    uint8_t queue_len;                       /**< number of values in the queue */
};

/**
 * Initializes the encoder for the first block of a time series.
 *
 * @param enc encoder state
 * @param config configuration of the time series
 * @param channel_state array with one entry per channel (config->channels entries), used by the
 *        encoder to store the previous values, must not be shared between encoders
 * @param buf buffer for the block
 * @param size size of the buffer, which is the maximum block size
 *
 * @retval 0 success
 * @retval -EINVAL invalid or unsupported configuration
 */
int lits_encoder_init(struct lits_encoder *enc, const struct lits_config *config,
                      struct lits_channel *channel_state, uint8_t *buf, size_t size);

/**
 * Adds a sample with one value per channel.
 *
 * @param enc encoder state
 * @param time timestamp in the unit of the time series
 * @param values one value per channel
 *
 * @retval 0 success
 * @retval -EALREADY sample discarded, as it has the same timestamp as the previous one (can
 *         usually be ignored)
 * @retval -ENOSPC sample can't be added to the current block, as the block is full or the time
 *         is too far after the start of the block (finish the block, reset the encoder and add
 *         the sample again)
 * @retval -ETIME sample can't be added to the current block, as the clock went backwards (same
 *         recovery as for -ENOSPC). Not returned for the first sample of a block, which can have
 *         any timestamp except for the one of the previous sample.
 * @retval -ERANGE a value is outside the range of the fixed-width value format
 * @retval -ENOMEM the buffer is too small for a single sample
 */
int lits_encoder_add(struct lits_encoder *enc, uint64_t time, const struct lits_value *values);

/**
 * Returns the size the block would have if it was finished now.
 *
 * The encoder holds back the last values until it has decided how to store them (e.g. as
 * packed group or repetition), so the bytes written to the buffer so far don't reflect the
 * actual size of the data.
 *
 * @param enc encoder state
 * @return size of the block in bytes (0 if no sample was added)
 */
size_t lits_encoder_size(const struct lits_encoder *enc);

/**
 * Returns the number of bytes written to the buffer so far.
 *
 * These bytes are final and don't change anymore until the encoder is reset. Values held back
 * by the encoder are not included (see lits_encoder_size()).
 *
 * @param enc encoder state
 * @return number of bytes at the beginning of the buffer, which are final
 */
size_t lits_encoder_written(const struct lits_encoder *enc);

/**
 * Finishes the block in the buffer.
 *
 * @param enc encoder state
 * @return length of the block (0 if no sample was added)
 */
size_t lits_encoder_finish(struct lits_encoder *enc);

/**
 * Prepares the encoder for the next block of the same time series (after finishing a block).
 *
 * @param enc encoder state
 */
void lits_encoder_reset(struct lits_encoder *enc);

/**
 * Calculates the IEEE CRC-32 (as used in Ethernet, ZIP and PNG).
 *
 * @param data data to calculate the checksum of
 * @param len length of the data
 * @return CRC-32
 */
uint32_t lits_crc32(const uint8_t *data, size_t len);

/**
 * Creates the end of block marker and CRC, which follow a block in checked data (files).
 *
 * In plain data (e.g. network messages), only the end of block marker (trailer[0]) is needed
 * to separate consecutive blocks.
 *
 * @param block finished block
 * @param len length of the block
 * @param trailer end of block marker and CRC (little-endian)
 */
void lits_block_trailer(const uint8_t *block, size_t len, uint8_t trailer[LITS_TRAILER_LEN]);

#ifdef __cplusplus
}
#endif

#endif /* LITS_LITS_H_ */
