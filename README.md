# LiTS for Zephyr

Zephyr module with an encoder for LiTS (Lightweight Time Series), a compact binary format for time-series data, designed to be encoded directly on microcontrollers with a few kB of RAM and to be sent over constrained networks (e.g. as CoAP payload) or stored in flash memory.

The format is described on [lits-data.org](https://lits-data.org). It is still under development and may change.

## Encoder

The encoder writes blocks into a buffer provided by the application, doesn't allocate memory and needs about 3 KB of flash (Cortex-M3, `-Os`) and 144 bytes of RAM for the encoder state plus the block buffer and 16 bytes per channel. Strings and binary data are not supported yet. Decoding is done on the receiving side, e.g. with the Rust implementation.

The encoder creates exactly the same blocks as the Rust reference implementation (incl. block splitting), which is checked with the test vectors in `tests/vectors/`.

Bit-packing of noisy integer signals can be disabled with `CONFIG_LITS_PACKING=n`, which reduces the encoder state to 64 bytes and the code size to about 2.3 KB. The blocks can still be read by all decoders, but noisy signals need more space (e.g. about 40% more for the test vector `int-noise`). The output is then the same as that of the Rust implementation with packing disabled.

## Usage

Add the repository to the west manifest of the application:

```yaml
manifest:
  projects:
    - name: lits-zephyr
      url: https://github.com/lits-data/lits-zephyr
      revision: main
      path: modules/lib/lits
```

Alternatively, pass it as extra module to the build:

    west build -b <board> <app> -- -DZEPHYR_EXTRA_MODULES=/path/to/lits-zephyr

Enable it in `prj.conf`:

    CONFIG_LITS=y

API overview (see [include/lits/lits.h](include/lits/lits.h)):

```c
#include <zephyr/sys/util.h>

#include <lits/lits.h>

static struct lits_channel channel_state[1]; /* one entry per channel */

static const struct lits_config config = {
	.time_unit = LITS_TIME_SECONDS(0),
	.time_zone = LITS_TZ_OFFSET(+1, 1, 0),
	.value_format = LITS_FMT_INT_BASE10(-1),
	.channels = ARRAY_SIZE(channel_state),
};
static struct lits_encoder enc;
static uint8_t block[256]; /* maximum block size */

lits_encoder_init(&enc, &config, channel_state, block, sizeof(block));

struct lits_value value = {.i = 231}; /* 23.1 */
int ret = lits_encoder_add(&enc, timestamp, &value);
if (ret == -ENOSPC || ret == -ETIME) { /* block is full or clock went backwards */
	size_t len = lits_encoder_finish(&enc);
	/* send or store block[0..len] */
	lits_encoder_reset(&enc);
	ret = lits_encoder_add(&enc, timestamp, &value);
}
```

The functions return 0 on success or a negative error code from `errno.h`. `lits_encoder_add()` returns `-EALREADY` if the sample was discarded because it has the same timestamp as the previous one, which can usually be ignored.

If the clock went backwards since the previous sample of the block (e.g. because the RTC was synchronized), `-ETIME` is returned instead of `-ENOSPC`, so that the application can log or count it. A new block has to be started in both cases. The first sample of a block can have an earlier timestamp than the previous block, so a step of the clock between two blocks is not reported.

## Sample

The sample in [samples/encoder](samples/encoder/README.md) encodes a simulated temperature and prints the resulting file as hex string. For a standalone workspace with Zephyr, the repository contains a west manifest (`west.yml`):

    mkdir lits-workspace && cd lits-workspace
    git clone https://github.com/lits-data/lits-zephyr lits-zephyr
    west init -l lits-zephyr
    west update
    west build -b native_sim/native/64 lits-zephyr/samples/encoder
    build/zephyr/zephyr.exe --stop_at=1

## Tests

The encoder is tested on the host against the test vectors of the Rust reference implementation (needs CMake and GCC or Clang with AddressSanitizer):

    cmake -S tests -B build/tests
    cmake --build build/tests
    ctest --test-dir build/tests

In a Zephyr workspace, the sample can also be built and run with Twister:

    west twister -T samples --integration

## License

Licensed under the [Apache License, Version 2.0](LICENSE) (SPDX: `Apache-2.0`), like Zephyr itself.
