/*
 * Copyright (c) The LiTS Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief LiTS BME280 sample
 *
 * Measures temperature, humidity and pressure with a BME280 sensor and encodes each quantity
 * as separate time series (the unit in the metadata applies to all channels of a time series).
 *
 * After each measurement, the number of bytes written to each block, the bytes added by the
 * sample with the types of the written tokens and the average number of bytes per sample in the
 * block are printed.
 *
 * Full blocks are printed as hex string, which contains a complete LiTS file (magic bytes,
 * block incl. metadata and trailer) and can be decoded with:
 *
 * @code{.sh}
 * echo <hex> | xxd -r -p > temperature.lits
 * lits-convert decode temperature.lits
 * @endcode
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <lits/lits.h>

/** Measurement interval in seconds */
#define INTERVAL 1

/** Maximum size of a block in bytes (at most 3 digits for the console output) */
#define BLOCK_SIZE 256

/** Time series of one quantity */
struct series
{
    const char *label;
    enum sensor_channel channel;
    /** Divisor to convert the value in milli-units to the stored resolution */
    int32_t divisor;
    struct lits_extension metadata[2];
    struct lits_config config;
    struct lits_encoder enc;
    struct lits_channel state;
    uint8_t block[BLOCK_SIZE];
    /** Number of samples in the current block */
    uint32_t samples;
    /** Bytes written to the current block before the last sample */
    size_t prev_written;
};

/** Name and unit of a series */
#define METADATA(name, unit) \
    { \
        { LITS_EXT_NAME, (const uint8_t *)(name), sizeof(name) - 1 }, \
        { LITS_EXT_UNIT, (const uint8_t *)(unit), sizeof(unit) - 1 }, \
    }

/**
 * All values are stored with two decimals, timestamps in seconds since start-up. The metadata
 * is repeated in every block, so that each block can be decoded on its own.
 */
#define SERIES_CONFIG(s) \
    { \
        .time_unit = LITS_TIME_SECONDS(0), \
        .time_zone = LITS_TZ_RELATIVE, \
        .value_format = LITS_FMT_INT_BASE10(-2), \
        .channels = 1, \
        .metadata = series[s].metadata, \
        .metadata_count = ARRAY_SIZE(series[s].metadata), \
        .repeat_metadata = true, \
    }

static struct series series[] = {
    {
        .label = "temperature",
        .channel = SENSOR_CHAN_AMBIENT_TEMP, /* °C */
        .divisor = 10,
        .metadata = METADATA("Temperature", "Cel"),
        .config = SERIES_CONFIG(0),
    },
    {
        .label = "humidity",
        .channel = SENSOR_CHAN_HUMIDITY, /* % */
        .divisor = 10,
        .metadata = METADATA("Humidity", "%"),
        .config = SERIES_CONFIG(1),
    },
    {
        .label = "pressure",
        .channel = SENSOR_CHAN_PRESS, /* kPa, stored as hPa with two decimals (Pa) */
        .divisor = 1,
        .metadata = METADATA("Pressure", "hPa"),
        .config = SERIES_CONFIG(2),
    },
};

static const struct device *const sensor = DEVICE_DT_GET_ONE(bosch_bme280);

/** Prints a value stored with two decimals (right-aligned with 8 characters) */
static void print_value(const struct lits_value *v)
{
    char str[16] = "---";

    if (!v->missing) {
        uint32_t abs = (uint32_t)(v->i < 0 ? -v->i : v->i);

        snprintk(str, sizeof(str), "%s%u.%02u", v->i < 0 ? "-" : "", abs / 100, abs % 100);
    }
    printk(" %8s", str);
}

static void print_legend(void)
{
    printk("\nWritten tokens: H = header of a new block, R = repetition, V = value, I = interval,\n"
           "                B = both interval and value, P = packed group of 8 values\n");
}

static void print_header(void)
{
    printk("\n%s\n%s\n",
           "   time |     temp      hum    press |       written to block (B)       |  average "
           "(B/sample)",
           "    (s) |     (°C)      (%)    (hPa) |  temp       hum        press     |    temp     "
           "hum   press");
}

static void print_hex(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        printk("%02x", data[i]);
    }
}

/** Finishes the current block of a series and prints it as LiTS file */
static void store_block(struct series *s)
{
    uint8_t trailer[LITS_TRAILER_LEN];
    size_t len = lits_encoder_finish(&s->enc);

    if (len == 0) {
        return;
    }
    lits_block_trailer(s->block, len, trailer);
    printk("block %s ", s->label);
    print_hex((const uint8_t *)LITS_MAGIC, LITS_MAGIC_LEN);
    print_hex(s->block, len);
    print_hex(trailer, sizeof(trailer));
    printk("\n");

    s->samples = 0;
    s->prev_written = 0;
    lits_encoder_reset(&s->enc);
}

/** Returns the length of a varint, whose first byte has the continuation bit `cont` */
static size_t varint_len(const uint8_t *data, size_t avail, uint8_t cont)
{
    size_t len = 1;

    if (data[0] & cont) {
        while (len < avail && (data[len++] & 0x80)) {
        }
    }
    return len;
}

/** Returns true if the byte is the tag of a packed group */
static bool is_packed(uint8_t tag) { return tag >= 0xC0 && tag != 0xFF; }

/**
 * Returns the type of the token at the beginning of data (see print_legend) and its length
 *
 * Only the value encodings of integer formats are supported.
 */
static char parse_token(const uint8_t *data, size_t avail, size_t *len)
{
    uint8_t tag = data[0];

    if (tag < 0x40) {
        *len = varint_len(data, avail, 0x20);
        return 'R';
    }
    if (tag < 0x60) {
        *len = varint_len(data, avail, 0x10);
        return 'I';
    }
    if (tag < 0x80) {
        size_t time_len = varint_len(data, avail, 0x10);

        *len = time_len;
        /* a packed group is returned as separate token, so that it's shown as "BP" */
        if (time_len < avail && !is_packed(data[time_len])) {
            size_t value_len;

            parse_token(&data[time_len], avail - time_len, &value_len);
            *len += value_len;
        }
        return 'B';
    }
    if (is_packed(tag)) {
        /* packed group of 8 values with (tag & 0x3F) + 1 bits each */
        *len = 1 + (size_t)(tag & 0x3F) + 1;
        return 'P';
    }
    *len = tag == 0xFF ? 1 : varint_len(data, avail, 0x20);
    return 'V';
}

/** Prints the bytes written to the current block and the tokens written for the last sample */
static void print_written(struct series *s)
{
    size_t written = lits_encoder_written(&s->enc);
    char added[16] = "";

    if (written != s->prev_written) {
        size_t n = 0;

        if (s->prev_written == 0) {
            /* only the header is written for the first sample */
            added[n++] = 'H';
        }
        else {
            for (size_t pos = s->prev_written; pos < written && n < 4;) {
                size_t len;

                added[n++] = parse_token(&s->block[pos], written - pos, &len);
                pos += len;
            }
        }
        snprintk(&added[n], sizeof(added) - n, "+%u", (unsigned int)(written - s->prev_written));
    }
    printk("  %3u %-5s", (unsigned int)written, added);
    s->prev_written = written;
}

/** Prints the average number of bytes per sample in the current block */
static void print_average(const struct series *s)
{
    uint32_t avg = (uint32_t)(lits_encoder_size(&s->enc) * 100 / s->samples);

    printk(" %4u.%02u", (unsigned int)(avg / 100), (unsigned int)(avg % 100));
}

static void measure(struct lits_value values[ARRAY_SIZE(series)])
{
    bool ok = sensor_sample_fetch(sensor) == 0;

    for (size_t i = 0; i < ARRAY_SIZE(series); i++) {
        struct sensor_value val;

        values[i].missing = !ok || sensor_channel_get(sensor, series[i].channel, &val) != 0;
        if (!values[i].missing) {
            values[i].i = sensor_value_to_milli(&val) / series[i].divisor;
        }
    }
}

int main(void)
{
    struct lits_value values[ARRAY_SIZE(series)];
    int ret;

    if (!device_is_ready(sensor)) {
        printk("sensor %s not ready\n", sensor->name);
        return 0;
    }
    for (size_t i = 0; i < ARRAY_SIZE(series); i++) {
        struct series *s = &series[i];

        ret = lits_encoder_init(&s->enc, &s->config, &s->state, s->block, sizeof(s->block));
        if (ret < 0) {
            printk("init failed: %d\n", ret);
            return 0;
        }
    }

    print_legend();
    print_header();

    for (uint32_t time = 0;; time += INTERVAL) {
        bool stored = false;

        k_sleep(K_TIMEOUT_ABS_MS((int64_t)time * MSEC_PER_SEC));
        measure(values);

        for (size_t i = 0; i < ARRAY_SIZE(series); i++) {
            struct series *s = &series[i];
            ret = lits_encoder_add(&s->enc, time, &values[i]);
            if (ret == -ENOSPC || ret == -ETIME) {
                store_block(s);
                stored = true;
                ret = lits_encoder_add(&s->enc, time, &values[i]);
            }
            if (ret < 0) {
                printk("encoding failed: %d\n", ret);
                return 0;
            }
            s->samples++;
        }
        if (stored) {
            print_header();
        }

        printk("%7u |", (unsigned int)time);
        for (size_t i = 0; i < ARRAY_SIZE(series); i++) {
            print_value(&values[i]);
        }
        printk(" |");
        for (size_t i = 0; i < ARRAY_SIZE(series); i++) {
            print_written(&series[i]);
        }
        printk(" |");
        for (size_t i = 0; i < ARRAY_SIZE(series); i++) {
            print_average(&series[i]);
        }
        printk("\n");
    }
    return 0;
}
