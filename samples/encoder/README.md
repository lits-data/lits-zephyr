# LiTS encoder sample

Encodes a simulated temperature (one value per minute, 1000 samples) into blocks of at most 128 bytes and prints the resulting LiTS file (incl. magic bytes, end of block markers and CRCs) as hex string after `file`.

Build and run on the native simulator, e.g. in a workspace created with the `west.yml` of this repository:

    west build -b native_sim/native/64 lits-zephyr/samples/encoder
    build/zephyr/zephyr.exe --stop_at=1 | grep '^file' | cut -c6- | xxd -r -p > sample.lits

Or with an existing Zephyr installation, passing the repository as extra module:

    west build -b native_sim/native/64 -s samples/encoder -d build/sample -- -DZEPHYR_EXTRA_MODULES=$PWD

The file can be decoded with `lits-convert` of the Rust implementation:

    lits-convert decode sample.lits

On other boards (e.g. `qemu_cortex_m3`), the output appears on the console.
