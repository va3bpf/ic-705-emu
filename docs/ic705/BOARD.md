# IC-705 board behaviour

What the stock firmware (E 1.40) expects from the board, and how the emulator
answers it. Pin assignments are in [IO_MAP.md](IO_MAP.md). Tags: **[FW]**
seen in the firmware, **[VM]** observed in the emulator, **[SM]** service
manual, **[HW]** measured on a real radio.

## Boot and power

- **Reset.** The RZ/A1H boots from SPI flash, executing in place at
  `0x18000000` (boot mode 3). The flash image is the decoded package: main
  body at 0, resources at `0xC00000`. A loader copied to `0x20004000` unpacks
  the main image to `0x20005000` [FW].
- **Cold start.** With no deep-standby cancel factor set, the firmware goes
  straight back to deep standby and waits in a WFI loop at `0x2007848C` [VM].
  The launcher polls the PC for that address before pressing POWER.
- **Power on.** A low on PWRK (P8_7) while in deep standby is cancel source
  10: the CPU restarts with DSFR bit 10 set, and the firmware takes the full
  bring-up path [FW] [VM]. It raises PWRS (P7_15) and PWRDS (P10_3), wakes
  the sub-CPU over SCTRG and sends it the power-on frames (IO_MAP.md).
- **Settings say "on".** An EEPROM saved while the radio was on makes the
  firmware power itself up after reset, without a key press [VM]. The
  launcher then skips its POWER press.
- **Power off.** Holding POWER about 1.3 s shows "POWER OFF.", sends the
  sub-CPU its off frames, stops the GNSS receiver (`@GSTP`, `@BUP`) and the
  Wi-Fi processor (`sl_Stop`), drops PWRS and PWRDS and enters deep standby
  [FW] [VM]. In the emulator this takes about 7 s from the press, 3 s of it
  the hold.
- **Deep standby in the model.** STBCR1 = `0xC0` (STBY | DEEP) plus a halted
  CPU counts as deep standby. A falling PWRK resets the CPU on its own thread
  and sets DSFR bit 10; VBUS (P3_9) uses the factor in `RZA1H_DSWAKE_BIT`.
  RAM and peripherals keep their state across the reset.

## Adjust (service) mode

At power on the firmware enters adjust mode (version window for M/S/DSP/FPGA)
when ARM ADC channel 6 reads 721..802 and two front-panel status bits are
set [FW]. A default of 0x300 (768) on every channel fell into that window, so
the launcher idles the ladders at 0x3FF.

## Front-panel inputs

| Control | Input the firmware reads | Model |
|---|---|---|
| MENU, FUNCTION, M.SCOPE, QUICK, EXIT, AUTO TUNE, SPEECH, VOX, CALL, RIT/ΔTX, MPAD, SCAN | resistor ladders on sub-CPU ADC channels 0, 1, 14, 15; levels 0x0C0, 0x400, 0x800, 0xC00, open 0xFFF (12-bit) | `qom-set /machine/subcpu adc "0=0x0c0"` |
| XFC | sub-CPU PC15 (XFCK), low = pressed | `qom-set /machine/subcpu pins "C15=0"`, `"C15=z"` releases |
| TWIN PBT, AF/RF-SQL, MULTI | quadrature encoders on P8_0/P8_1, P8_8/P8_9, P8_10/P8_11 (MULTI active low), sampled from the ADC tick | Gray steps through `qom-set /machine/gpio pins` |
| Main dial | MTU2 channel 1 in phase-counting mode; 10 Hz per count in the default step | `qom-set /machine/mtu2 dial N` |
| MIC UP, DN, V/M | ARM ADC channel 6 ladder (10-bit): 160–236, 56–124, 312–397, 509–597 = levels 0–3, released ≥ 836 | `qom-set /machine/adc vals "6=90"` |
| ARM ADC channels 4, 5 | two more ladders (412–880 = levels 1–4, released ≥ 920) | idle 0x3FF |
| Battery | ARM ADC channel 7 (BTVIN, 0.359 × battery voltage, 10-bit of 3.3 V): 0x300 = 6.9 V shows one red bar (low), 0x337 = 7.4 V two bars, 0x391 = 8.2 V full | the launcher sets 0x391; `qom-set /machine/adc vals "7=0x337"` |
| POWER | PWRK, P8_7, low = pressed | `qom-set /machine/gpio pins "8_7=0"` |

Short key presses need about 4 s of wall time between them in the emulator
to be seen separately [VM].

## Touch panel

A TSC2046-class touch ADC bit-banged on port 3 (IO_MAP.md), commands 0xD0 (X)
and 0x90 (Y), 12-bit results, pen-down on /PENIRQ [FW]. Raw X grows to the
left and raw Y upwards: corner to corner about 450..3630 and 760..3370 [HW].
The first steady reading as a finger lands can be off by several hundred;
the next one is right [HW]. The model takes raw coordinates from the `touch`
machine property; the GTK window and the remote panel convert mouse pixels.

### Calibration

Eight raw values, measured at four calibration crosses whose centres are at
pixels (25, 25), (454, 25), (25, 246) and (454, 246) [FW]. The firmware loads
them at start-up (`0x2008d080`):

1. 16 bytes from EEPROM address 0x3FF40 (the linear address the settings
   reader `0x2005e698` takes) must read `SX4075 V0.10-000`;
2. then 16 bytes from 0x3FF30: eight little-endian 16-bit values;
3. left X and top Y values must be 2048..4095, right X and bottom Y below
   2048.

If any check fails it uses defaults built into the code. The emulator's
blank EEPROM gets the defaults.

| 0x3FF30 + | Value | Default | Into RAM |
|---|---|---|---|
| 0 | X at the top-left cross | 3705 | `0x20380476` |
| 2 | Y at the top-left cross | 3351 | `0x2038047e` |
| 4 | X at the top-right cross | 418 | `0x2038047a` |
| 6 | Y at the top-right cross | 3337 | `0x2038047c` |
| 8 | X at the bottom-left cross | 3702 | `0x20380474` |
| 10 | Y at the bottom-left cross | 655 | `0x20380482` |
| 12 | X at the bottom-right cross | 413 | `0x20380478` |
| 14 | Y at the bottom-right cross | 651 | `0x20380480` |

A real radio's values differ from the defaults by up to about 100 [HW].

From raw (x, y) to pixels [FW], `interp(v, from[2], to[2])` being straight-
line interpolation (`0x20126ec0`, clamped to the ends only where noted):

- X (`0x2008d4f8`): the raw X of the left edge at this height,
  `left = interp(y, {Y bottom-left, Y top-left}, {X bottom-left, X top-left})`
  clamped, and of the right edge,
  `right = interp(y, {Y bottom-right, Y top-right}, {X bottom-right, X top-right})`
  clamped; then `x' = interp(x, {right, left}, {25, 454})`, at most 479,
  and the pixel is `479 - x'`.
- Y (`0x2008d5b0`): the same with the axes swapped:
  `top = interp(x, {X top-right, X top-left}, {Y top-right, Y top-left})`,
  `bottom = interp(x, {X bottom-right, X bottom-left}, {Y bottom-right, Y bottom-left})`,
  `y' = interp(y, {bottom, top}, {25, 246})`, at most 271, pixel `271 - y'`.

With the defaults, raw 500..3500 is about X 443..52 and Y 259..12 [VM].
The RAM block at `0x2038044c` keeps the filtered raw position (+16, +18) and
the last pixel position (+20, +22).

## Settings EEPROM

Two 1 Mbit GT24C1024-class EEPROMs on RIIC0, IC705 at device addresses
0x50/0x51 and IC706 at 0x52/0x53 (the low bit is address bit 16), two
address bytes [SM] [HW]. The firmware sees one 256 KB space of 64-byte
stripes taken from the two chips in turn: address bit 6 picks the chip
(0: IC705), the chip address is `(addr >> 7) << 6 | (addr & 0x3F)`
(`0x2005c41c`) [FW] [HW]. Settings are stored as 64-byte records with a
primary and a backup copy [FW]. The emulator keeps the two chips as one
array, IC706 from 0x20000 on [VM]. The firmware writes through the RIIC0 peripheral but reads by
bit-banging the same pins (P1_0 SCL, P1_1 SDA open drain). Both paths share
one image, saved to `RZA1H_IC705_EEPROM` between sessions [VM]. A blank
EEPROM starts in Japanese.

The firmware's own calls take a linear address, a buffer and a length:
read `0x2005e3d8` (and `0x2005e698`), write `0x2005e464`; both split the
transfer at 64-byte stripes [FW].

### What the firmware keeps where

On one radio (E 1.40) everything below 0x3AC00 is written;
0x3AC00..0x3FB3F is mostly blank (0xFF), with the stock firmware's records
scattered in it [HW]. About 160 of the firmware's ~380 EEPROM calls compute
their address at run time (records by index), so a blank range is not
proof that the firmware never writes it.

Ranges the firmware reads or writes at fixed addresses [FW]:

| Range | What |
|---|---|
| 0x00000.. | records by index (memory channels and the like), not mapped yet |
| 0x2EA3B..0x353F0 | blocks of 800, 2400, 4800 and 416 bytes |
| 0x35591..0x37DAE+728 | setting groups of 1..1000 bytes |
| 0x3934C..0x39A65 | single settings, 1..240 bytes each (`0x200f5b30`..`0x200f6190` write them) |
| 0x3A780..0x3A8CB | 332 bytes, then 73-byte records |
| 0x3AB80..0x3C0A6 | 5000 + 100 + 313 bytes |
| 0x3D430 | 16 bytes |
| 0x3FB40..0x3FB5F | small flags; 0x3FB47 (10 bytes) and 0x3FB51 (11 bytes) end in an 8-bit sum |

The last kilobyte holds blocks marked with 16-byte tags [FW] [HW]:

| Tag at | Tag | Data | What |
|---|---|---|---|
| 0x3FF80 | `SX4075 V1.91-000` + `Chip2`, `Chip1` | (128 bytes in all) | "formatted": compared with a copy in the firmware at start-up (`0x20077ce0`) |
| 0x3FCC0 | `SX4075 V4.51-E00` | 0x3FCD0, 6 bytes | settings version; checked at start-up against the versions this firmware takes (`0x20077d30`) |
| 0x3FC70 | `SX4075 V1.91-000` | 0x3FC80, 5 bytes | factory data; 0x3FC80 is read by many parts of the firmware |
| 0x3FCE0 | `SX4075 V0.00-000` | 0x3FD00, 404 bytes | probably the factory adjustment values; read early in start-up (`0x20006910`) |
| 0x3FF40 | `SX4075 V0.10-000` | 0x3FF30, 16 bytes | touch calibration (above) |
| 0x3FF70 | `SX4075 V0.00-000` | 0x3FF50, 30 bytes | model name and serial number, ASCII |

At start-up (`0x2007b3b4`) [FW]:

1. If the 128 bytes at 0x3FF80 differ from the firmware's copy, the EEPROM
   is formatted: the settings version is written to 0x3FCC0, the tags at
   0x3FC70, 0x3FCE0, 0x3FF40 and 0x3FF70 are overwritten with 0xFF (the
   factory data behind them is then no longer taken), other blocks are
   initialised, and the 128 bytes are written last.
2. If the version at 0x3FCC0 is not one it takes, the settings are reset
   (`0x2007a1b0`).
3. 0x3FCC0 may instead start with `Partial` or `VFO Rst` (7 bytes, written
   by the reset functions); at start-up those lead to a partial or VFO
   reset (`0x20077e04`, `0x20077e50`).

So a blank or foreign 0x3FF80 costs a radio its factory adjustment and
touch calibration. Nothing of ours writes the EEPROM.

## Other devices

| Device | Bus | What the firmware needs | Model |
|---|---|---|---|
| Battery charger, BQ2571x class | RIIC1 0x6B | 16-bit registers; writes ChargeOption0 at power on | register file |
| RTC, RX-8803 | RIIC1 0x32, interrupt IRQ0 | polled in the standby loops | IRQ0 once per second; the running clock stays 0:00 |
| Wi-Fi, TI SimpleLink NWP | RSPI1, P2_0/P2_1/P2_4 power pins, P2_5 interrupt | init-complete, device version, `sl_Stop` stop-complete | answers the control traffic; no networking. `RZA1H_IC705_WLAN=off` |
| GNSS, Sony CXD56xx style | SCIF2 | `@CMD args` answered by `[CMD] Done` | every command acknowledged after 10 ms; no NMEA. `RZA1H_IC705_GPS=off` |
| Main DSP (SHARC) | RSPI3 | version handshake at boot | version answered. `RZA1H_IC705_DSP_READY=off` |
| DV DSP (C5517) | RSPI0 | version handshake at boot | version answered. `RZA1H_IC705_DV_READY=off` |
| DSP/FPGA image flash | RSPI4, SPI NOR | DSP program read at boot | backed by the package's DSP image |
| FPGA | | configuration handshake | done at once |
| Sub-CPU | SCIF3 + handshake lines | its own firmware (aux2) | STM32L0 model running the decoded image; see IO_MAP.md |
| SD card | SDHI0 (`0xE804E000`), DMAC channel 7 for sectors | SD/SDHC bring-up, then single- and multi-block reads and writes; makes its `IC-705/` folders on a FAT32 card | the shared `sdhi.c` with QEMU's `sd-card`; `--sd` attaches an image [VM] |

A full-screen RGB565 boot logo would sit at flash `0xFC0000` with the tag
"ICOM INC 2019.12" at `0x18FFFFF0`. The package does not carry it, so the
firmware skips it [FW].

## Not modelled

RF, audio samples, the DSPs' signal processing, the FPGA's logic, Bluetooth,
networking and a GNSS fix.
