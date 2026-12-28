/*
 * Copyright (c) The LiTS Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief LiTS encoder sample
 *
 * Encodes a simulated temperature (one value per minute) into blocks of at most 128 bytes and
 * prints the resulting LiTS file as hex string, which can be converted and decoded with:
 *
 * @code{.sh}
 * xxd -r -p file.hex file.lits
 * lits-convert decode file.lits
 * @endcode
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <lits/lits.h>

#define SAMPLES 1000

static const uint8_t name[] = "Temperature";
static const uint8_t unit[] = "Cel";

static const struct lits_extension metadata[] = {
    { .type = LITS_EXT_NAME, .value = name, .len = sizeof(name) - 1 },
    { .type = LITS_EXT_UNIT, .value = unit, .len = sizeof(unit) - 1 },
};

/** One entry per channel */
static struct lits_channel channel_state[1];

/** Temperature in 0.1 °C, timestamps in seconds since the Unix epoch, local time UTC+01:00 */
static const struct lits_config config = {
    .time_unit = LITS_TIME_SECONDS(0),
    .time_zone = LITS_TZ_OFFSET(+1, 1, 0),
    .value_format = LITS_FMT_INT_BASE10(-1),
    .channels = ARRAY_SIZE(channel_state),
    .metadata = metadata,
    .metadata_count = ARRAY_SIZE(metadata),
};

static struct lits_encoder enc;
static uint8_t block[128];

static void print_hex(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        printk("%02x", data[i]);
    }
}

/** Finishes the current block and "stores" it in the file (printed as hex) */
static void store_block(void)
{
    uint8_t trailer[LITS_TRAILER_LEN];
    size_t len = lits_encoder_finish(&enc);

    if (len == 0) {
        return;
    }
    lits_block_trailer(block, len, trailer);
    print_hex(block, len);
    print_hex(trailer, sizeof(trailer));
    lits_encoder_reset(&enc);
}

int main(void)
{
    int32_t temperature = 215;
    uint32_t rng = 1;
    int ret;

    ret = lits_encoder_init(&enc, &config, channel_state, block, sizeof(block));
    if (ret < 0) {
        printk("init failed: %d\n", ret);
        return 0;
    }

    printk("file ");
    print_hex((const uint8_t *)LITS_MAGIC, LITS_MAGIC_LEN);

    for (int i = 0; i < SAMPLES; i++) {
        /* random walk with rare changes */
        rng = rng * 1103515245u + 12345u;
        if ((rng >> 16) % 8 == 0) {
            temperature += (int32_t)((rng >> 20) % 3) - 1;
        }

        struct lits_value value = { .i = temperature };
        uint64_t time = 1700000000ull + 60ull * (uint64_t)i;

        ret = lits_encoder_add(&enc, time, &value);
        if (ret == -ENOSPC || ret == -ETIME) {
            store_block();
            ret = lits_encoder_add(&enc, time, &value);
        }
        if (ret < 0) {
            printk("\nencoding failed: %d\n", ret);
            return 0;
        }
    }
    store_block();
    printk("\nencoded %d samples\n", SAMPLES);
    return 0;
}
