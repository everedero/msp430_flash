# Zephyr MSP430 dump tool

Reads the flash of an MSP430 with the original CPU core (1xx/2xx/4xx, JTAG ID 0x89,
e.g. MSP430G2xx) over Spy-Bi-Wire.

It runs on any Zephyr board with two free 3.3 V GPIOs, selected in the devicetree. It was
tested on a Nucleo-F756ZG, a Nucleo-H745ZI-Q and an Arduino Due.

It prints the info memory (0x1000–0x10FF) and main flash (0xE000–0xFFFF) as Intel HEX on the
`zephyr,console` UART.

It can also erase and write main flash, as a build option (see "Write main flash"). The default
build only reads.

This is a port of TI SLAU320 Replicator430. Info flash erase and write, mass erase and e-fuse
blowing are not provided.

This whole project was vibe-coded, do not use for reference.

## Wiring

| Arduino header | Nucleo-F756ZG | Nucleo-H745ZI-Q | nRF52 DK | Arduino Due | Target            | Pad label (typical) |
|----------------|---------------|-----------------|----------|-------------|-------------------|---------------------|
| D3             | PE13          | PE13            | P0.14    | PC28        | TEST / SBWTCK     | TEST                |
| D2             | PF15          | PG14            | P0.13    | PB25        | RST/NMI / SBWTDIO | TDIO, RST           |
| 3V3            |               |                 |          |             | DVCC              | VCC                 |
| GND            |               |                 |          |             | DVSS              | GND                 |

- Power the target from the probe board's 3V3 only. Remove the target's battery or USB/charge
  supply so it is not powered from two sources. If the target must keep its own supply,
  connect only TEST, RST and GND, and add about 1 kΩ in series on TEST and RST when its
  VCC is below 3.3 V.
- SBW fails if RST has a capacitor larger than about 2.2 nF. Remove it if needed.
- The probe GPIOs must be 3.3 V. A 5 V MCU needs a level shifter, since the target is
  1.8–3.6 V.

## Porting to another board

Add `boards/<board>.overlay` naming the two pins. Any GPIO controller works:

```dts
/ {
	zephyr,user {
		sbwtck-gpios = <&gpio0 16 GPIO_ACTIVE_HIGH>;  /* -> target TEST */
		sbwtdio-gpios = <&gpio0 15 GPIO_ACTIVE_HIGH>; /* -> target RST */
	};
};
```

On boards with an `arduino_header` node, `<&arduino_header ARDUINO_HEADER_R3_D3 0>` also works
(see the nRF52 DK overlay). Extra flags such as `GPIO_PULL_UP` on SBWTDIO are applied as given.
Without the overlay, the build stops with "add sbwtck-gpios and sbwtdio-gpios to zephyr,user".
The board also needs a `zephyr,console` UART that supports polling (USB CDC ACM is fine), and
its HAL module in `west.yml`.

## Build and flash

See Zephyr documentation to build the project.

Example build:
```bash
west build -p -b nucleo_f756zg msp430_sbw_dump
west flash
```

## Record the firmware dump

The dump runs once, 12 s after boot so the host (and ModemManager probing the new port) can
settle after USB enumeration, and takes about 6–25 s. Start capturing, then reset the probe
board (press its reset button, or reflash):

```bash
stty -F /dev/ttyACM0 115200 raw -echo
timeout 60 cat /dev/ttyACM0 > capture.txt
grep '^:' capture.txt | tr -d '\r' > dump.hex
objcopy -I ihex -O binary dump.hex dump.bin  # also validates the record checksums
```

Log lines (`device ID`, `reset vector`, `dump done`) share the UART with the dump. The `grep`
keeps only the HEX records.

## Write main flash

Write mode replaces the dump: the probe erases main flash, writes an image, and reads it back.
It supports only 8 KB MSP430G2xx parts (device ID 0x2452, main flash 0xE000–0xFFFF). Dump the
target first, and keep that dump as a backup.

| Option                    | Use                                                              |
|---------------------------|------------------------------------------------------------------|
| `CONFIG_SBW_FLASH_IMAGE`  | Absolute path to a raw `.bin` of exactly 8192 bytes              |
| `CONFIG_SBW_EXPECT_TLV`   | Word at 0x10C0 of the target. Required in both write modes       |
| `CONFIG_SBW_SEGMENT_TEST` | Write then erase 0xFC00–0xFDFF only. Cannot be used with an image |

The word at 0x10C0 differs between chips, so it protects against writing to the wrong board.
In the dump, the record `:1010C000` starts with it, low byte first: `3412...` means `0x1234`.

Make an image from a dump (this drops info flash), then build:

```bash
objdump -h dump.hex                                                # .sec2 is at 0xe000
objcopy -I ihex -O binary --only-section=.sec2 dump.hex main.bin
stat -c %s main.bin                                                # must be 8192
west build -p -b nucleo_f756zg msp430_sbw_dump -- \
  -DCONFIG_SBW_FLASH_IMAGE=\"/abs/path/main.bin\" -DCONFIG_SBW_EXPECT_TLV=0x1234
```

Run the segment test first on a new setup, with
`-DCONFIG_SBW_SEGMENT_TEST=y -DCONFIG_SBW_EXPECT_TLV=0x1234`. It stops if the segment is not blank.

The job runs 12 s after each probe reset and ends with one `PASS` or `FAIL` line. If main flash
already equals the image, it logs `identical, nothing written` and does not touch the flash.
Flash the default build again when finished.

- Info flash is never erased or written, and is compared before and after. Its segment A
  (0x10C0–0x10FF) holds the factory clock calibration.
- The erase and write pulses must run at 257–476 kHz. The probe calibrates and logs
  `flash strobes N ns, N kHz` at start-up, and stops before touching the target if the rate is
  out of range.
- After a failed erase or write, fix the cause and reset the probe to retry. SBW access does
  not depend on the flash contents.

## Checking the result

- **`device ID 0x....`**: the value read at 0x0FF0. Compare it with the datasheet.
- **`reset vector`**: it should point into main flash.
- **Two recordings**: take two and `cmp` them. Any difference means marginal SBW timing.
- **Info segment A checksum** (2xx): the stored word at 0x10C0 plus the XOR of the words
  0x10C2–0x10FF should be 0.

Error messages:

| Message                         | Meaning                                                     |
|---------------------------------|-------------------------------------------------------------|
| `no JTAG ID 0x89 (last read 0xff)` | SBWTDIO floats high: no target, or TEST not connected   |
| `no JTAG ID 0x89 (last read 0x00)` | SBWTDIO held low: target unpowered, or TEST/RST swapped |
| `JTAG fuse blown`               | flash cannot be read over JTAG/SBW                          |
| `too slow for SBW`              | the board cannot keep SBWTCK low < 7 µs; see Tuning          |

## Tuning

`CONFIG_SBW_HALF_PERIOD_NS` (default 1000, range 0–3000) is the delay in each SBWTCK phase.
It is a busy loop calibrated against the cycle counter at start-up, because `k_busy_wait` costs several µs on some MCUs.
SBWTCK must never stay low longer than 7 µs, or the target leaves SBW mode. IRQs are locked
across each low phase for this reason. Set it per board in `boards/<board>.conf`, or pass
`-DCONFIG_SBW_HALF_PERIOD_NS=0` after `--`. Use 0 on slow MCUs, where GPIO calls alone take
about 1 µs.

At start-up the probe calibrates the delay loop, then times 1000 SBWTCK low phases of the
longest (TDO) slot, and logs `SBWTCK low phase N ns`. If that reaches 7 µs, it stops with
`too slow for SBW` before touching the target. Lower the delay, or use a faster GPIO driver.
A logic analyser on SBWTCK gives the exact timing.

To dump a part with more flash, extend `regions[]` in `src/main.c`.

## References

- Texas Instruments, *MSP430 Programming With the JTAG Interface* (SLAU320), and its
  Replicator430 reference firmware (original CPU core, 1xx/2xx/4xx). `src/jtag430.c` ports
  a subset of `JTAGfunc430.c` and `LowLevelFunc430.c`: Spy-Bi-Wire entry, TAP reset, fuse
  check, CPU halt and release, word memory read, and main flash erase and write.
  <https://www.ti.com/lit/pdf/slau320>
- ddcc/Replicator430: a GitHub copy of the TI Replicator430 sources, used as the code
  reference (commit `2d7ea0f`, 2018-03-10). <https://github.com/ddcc/Replicator430>
