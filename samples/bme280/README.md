# LiTS BME280 sample

Measures temperature, humidity and pressure with a BME280 sensor every second and encodes each quantity as a separate time series with two decimals (the unit in the metadata applies to all channels of a time series, so the quantities can't be stored as one vector).

After each measurement, the console shows the values and for each series the number of bytes written to the block, the bytes added by the sample with the types of the written tokens and the average number of bytes per sample in the block (incl. values held back by the encoder):

```
Written tokens: H = header of a new block, R = repetition, V = value, I = interval,
                B = both interval and value, P = packed group of 8 values

   time |     temp      hum    press |       written to block (B)       |  average (B/sample)
    (s) |     (°C)      (%)    (hPa) |  temp       hum        press     |    temp     hum   press
      0 |    21.20    42.51  1019.98 |   23 H+23    18 H+18    20 H+20  |   26.00   21.00   23.00
      8 |    21.19    42.62  1019.98 |   23         23 P+5     24 P+4   |    3.11    3.00    2.78
```

The encoder holds back values until it has decided how to store them, e.g. up to 8 values for a packed group or the number of repetitions. Bytes are only shown as written once they are final. A new block starts with the header incl. name and unit, which are repeated in every block.

The values are only examples. If the sensor can't be read, the values are stored as missing.

Blocks are limited to 256 bytes. Each full block is printed as a complete LiTS file (magic bytes, block with metadata and trailer) after `block <series>`, which can be decoded with `lits-convert` of the Rust implementation:

    echo <hex> | xxd -r -p > temperature.lits
    lits-convert decode temperature.lits

The sample runs on any board with a `bosch,bme280` node in the devicetree, e.g. the Olimex LoRa-STM32WL-DevKit:

    west build -b olimex_lora_stm32wl_devkit lits-zephyr/samples/bme280
    west flash
