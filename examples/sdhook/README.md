# Boot from the SD card, or the stock firmware

A small patch to the stock IC-705 loader. When the radio is switched on
with POWER and the card holds a valid `\IC-705\BOOT.BIN`, the program on
the card runs. Otherwise the stock firmware starts, unchanged. It hooks the
loader the same way as sq6emm's custom firmware.

The patch goes into an official firmware package (`705E140.dat`), which
the radio installs through its own updater: SET > SD Card > Firmware
Update. Installing the official package again removes the patch.

## When the card is used

The program on the card runs only if all of these are true:

- the radio was switched on with POWER (not, for example, restarted after a
  firmware update);
- POWER is not held for 0.5 s. Holding it is the escape: the stock firmware
  starts at once, with no flashes;
- the slot's card-detect switch says a card is in, read as a GPIO, and
  SDHI0's own card detect agrees within 1 s;
- the card starts up and holds FAT16 or FAT32;
- `\IC-705\BOOT.BIN` exists and its header is valid: magic, version,
  header CRC, load range, entry point, and the CRC-32 of the whole program.

In every other case the stock firmware starts. A card without `BOOT.BIN`
works as usual.

## The two ways back to the stock firmware

They use as little hardware as possible, and nothing of each other's
beyond the CPU:

| Escape   | Uses                                                        |
|----------|-------------------------------------------------------------|
| POWER    | the CPU's cycle counter, the POWER pin (P8_7)               |
| No card  | the CPU's cycle counter, two GPIO pins: the slot's power switch (P11_3) and card-detect switch (P11_4) |

Neither needs the SD controller, a peripheral clock or an MMU change.
The cycle counter is part of the CPU core. The hook does not use OSTM0:
nothing before the hook starts its module clock.

Only with a card detected does the hook start the SD controller. From then
on:

- every wait loop ends on a time limit and also on a count limit, so it
  ends even if the counter stops;
- every failure puts back what the hook changed (slot power, SDHI0 clock,
  pins, MMU entry, cycle counter) and starts the stock firmware;
- any exception (abort, undefined instruction) goes to the hook's own
  vectors, which put the hardware back the same way and start the stock
  firmware. An exception during that clean-up starts the stock firmware
  at once.

## The SD slot

At reset nothing is set up for the card (service manual, MAIN UNIT 6/8):

- the slot has no power. Its 3.3 V comes through Q801/Q802 from SDPWS
  (P11_3), which must drive high;
- SD_CD (P11_4) is pulled up to that same 3.3 V. Without slot power it
  reads low, as if a card were in. The hook switches the power on before it
  reads SD_CD;
- SDHI0's module clocks are stopped (STBCR12 bits 3:2). After its reset is
  released, SDHI0 reports the card (SD_INFO1 bit 5) only after the card
  detect time in SD_OPTION.CTOP: reset value P1 x 2^24, 262 ms. The hook
  waits up to 1 s;
- the pins P11_4 to P11_11 are GPIO. The stock firmware puts them in
  alternative mode 2; `sd_board_on()` (`examples/sdboot/sd.c`) uses the
  same settings, in the same order.

## Build

```sh
sh examples/sdhook/build.sh firmware/705E140.dat
```

This makes:

- `hook.bin`: the hook (about 8 KB), placed at bootstrap offset `0x5000`;
- `BOOT.BIN`: the example program `examples/sdboot/app` with its 512-byte
  header (`mkboot.py`);
- `705SDB40.dat`: the patched package. `make_dat.py` checks the stock
  bootstrap MD5 (`9f97d0004c205a5d5bb247578098e153`) first, then decodes
  the result again to check it.

`DIAG=1 sh examples/sdhook/build.sh firmware/705E140.dat` builds the
diagnostic hook instead: `hook_diag.bin` and `705SDB4D.dat`. It shows on the
POWER LED what it does:

- a restart that is not a POWER switch-on (after a firmware update, say): two
  short flashes, then the stock firmware;
- a POWER switch-on with POWER held for 0.5 s: the stock firmware at once;
- a POWER switch-on: the LED on for 3 s (timed by the cycle counter), then
  the program on the card, or, if it cannot start one, a code: a group of
  flashes per number, the code twice, then the stock firmware.

| Code       | Meaning                                                   |
|------------|-----------------------------------------------------------|
| 1, 1       | SD_CD never read low: no card                             |
| 2, s, e    | `sd_init` failed at step s (1 card detect, 2 clock, 3 CMD0, 4 ACMD41, 5 CMD2, 6 CMD3, 7 CMD7, 8 CMD16, 9 transfer clock) with error e (1 no card, 2 time-out, 3 card error, 4 busy, 5 unusable) |
| 3, e       | no FAT16/32 file system (6 none, 7 FAT12)                 |
| 4, 8       | no `\IC-705` directory                                    |
| 5, 8       | no `BOOT.BIN`                                             |
| 6, n       | `BOOT.BIN` header: 1 size, 2 read, 3 magic or CRC, 4 load range |
| 7, n       | loading: 1 read, 2 image CRC                              |
| 8          | an exception                                              |

To wrap your own program:
`python3 mkboot.py prog.bin BOOT.BIN [--load 0x20100000] [--entry ADDR]`.
The program is loaded to `0x20100000` by default, and must be linked to
run at its load address. The entry point defaults to the load address.

## What the patch changes

In the bootstrap (flash `0x18000000`), and nothing else:

| Offset   | Stock         | Patched                                    |
|----------|---------------|--------------------------------------------|
| `0x88`   | `0x9BC`       | `0x9C4`: copy 8 more bytes of loader to RAM |
| `0x4944` | `bl 0x200045F4` | `bl 0x200049BC`                          |
| `0x49BC` | `FF` x 8      | `ldr pc, =0x18005000`                      |
| `0x5000` | `FF`          | the hook                                   |

sq6emm's firmware uses the same call site and the same free space after
the loader on real radios.

The loader runs with its own MMU mapping, which does not cover SDHI0
(`0xE804E000`). The hook maps that 1 MB section while it reads the card,
then puts the old entry back. Before it jumps to a program, it cleans the
data cache and turns the MMU and caches off, as the loader does before it
starts the stock firmware.

The program starts in ARM state with IRQ/FIQ off, the MMU and caches off,
the slot powered and SDHI0 set up. It must set its own stack and timers.
Every other module clock is still stopped, and nothing has set up the LCD:
its supply (PWRS), VDC5's panel clock, timings and pins, or the backlight,
which the sub-CPU drives.

## Reading the card

The hook brings the card up the way the stock firmware does: identification
at 250 kHz, then 4 data lines (ACMD6), high speed (CMD6) and SD_CLK 32 MHz.
A card that refuses a step stays on the step before: 1 line, or 16 MHz.
`BOOT.BIN` is read with multi-block reads (CMD18), up to 128 sectors each,
one per run of consecutive clusters. The CPU moves the data (no DMA).

Measured in the emulator, a 4 MB `BOOT.BIN`:

| Bus             | Load time | Rate      | Of that, on the SD bus |
|-----------------|-----------|-----------|------------------------|
| 1 line, 16 MHz  | 2.40 s    | 1.75 MB/s | 2.40 s                 |
| 4 lines, 32 MHz | 0.56 s    | 7.6 MB/s  | 0.27 s                 |

The stock firmware's own boot reads 4.2 MB in 0.28 s of bus time, the same
rate. The rest of the 0.56 s is the CPU reading `SD_BUF0`, which the emulator
charges at 256 ns per access; on the chip it is probably less. The example
`BOOT.BIN` is 4 KB.

## The example program

`examples/sdboot/app` (`BOOT.BIN`) uses the CPU's cycle counter, the LCD,
the POWER LED and the POWER key:

- it brings the LCD up as the stock firmware does (`app/lcd.c`), and shows
  its uptime and how many frames the sub-CPU acknowledged;
- the backlight follows the light sensor (PHOTOL, AN0) as the stock
  automatic backlight does: brighter within about a second, darker over
  ten to twenty seconds (`docs/ic705/IO_MAP.md`, Automatic backlight);
- the POWER LED stays on while it runs, as with the stock firmware (a
  blinking LED there means sleep);
- holding POWER for 1 s switches off as the stock firmware does: backlight
  and LCD off, LED off, PWRS low, slot power off, deep standby with POWER as
  the only wake-up. The next switch-on goes through the hook again.

## Tested in the emulator

The emulator models the slot as described above: SDPWS powers the card,
SD_CD follows the power and the card (`qemu/machine/sdhi.c`,
`qemu/ic705/board.c`). With that model the first version of this hook,
which did none of this, never found the card.

It also models what the chip leaves at reset and at a deep-standby
wake-up, which is a reset too: STBCR3 to STBCR12 stop every module except
SPIBSC0. OSTM0/1, SCIF0..7, VDC50 and SDHI0 then read 0 and ignore writes.
The LCD shows a picture only when it is set up as on the radio
(`RZA1H_DEBUG=vdc5` says what is missing). SDHI0 takes
the bus time of the programmed SD_CLK and bus width for each command and
block. The stock firmware clears exactly the STBCR bits of the modules it
uses (OSTM0/1, SCIF2/3, RIIC0/1, VDC50, SDHI0) and runs as before.

In the emulator the hook's times do not match wall-clock time. Its cycle
counter runs at 1 GHz, not 384 MHz. While the hook polls the POWER pin,
emulated time also runs slower than real time. Measured: the LED started
to blink about 10 s after POWER went down. Tests switch the radio on with
a short press (`ic705_emu.py --press 0.5`, or 0.3 s through QMP) and
escape with a 15 s press.

`system_reset` is no use for these tests. After a reset the stock firmware
switches itself on (no POWER wake, so the hook stands aside), and after a
few resets the emulated radio hangs. Switch off with POWER instead, or
restart the emulator. Restarting is the emulator's version of taking the
battery out.

Each case is a fresh emulator run:

1. Good card: the program on the card runs.
2. No card: stock firmware.
3. `BOOT.BIN` with one byte changed (CRC fails): stock firmware, with the
   SD card working.
4. A card without `BOOT.BIN`: stock firmware, with the SD card working.
5. Good card, POWER held for 8 s: stock firmware.
6. A build that aborts on purpose while reading the card: stock firmware,
   with the SD card working.
7. Stock 705E140 with a card: works as before with the stricter model.

The full path through the updater, with this version:

1. Stock 705E140, card with `705SDB40.dat`, `705E140.dat` and `BOOT.BIN`.
   Install `705SDB40`: the flash bootstrap then equals the package's, and
   the hook at `0x5000` equals `hook.bin`. The radio restarts into the
   stock firmware.
2. Switch off with POWER, switch on with a short press: the program on
   the card runs (twice, each after an emulator restart).
3. Switch off, switch on holding POWER: stock firmware (three times).
4. Install `705E140.dat`: the bootstrap MD5 is the stock value
   (`9f97d000...e153`) again. A short press with the same card then starts
   the stock firmware.

## On a real radio

![The example program running from the SD card on an IC-705](../../docs/images/sdhook-real-radio.jpg)

Installed on an IC-705 (E, 1.40) with `705SDB4D.dat`, the program on the
card runs, shows its screen, and switches off and on again with POWER.

Two things the LCD needed, found only on the radio:

- The display unit has its own supply switch, LCD_PWS on P8_15 (service
  manual p80, J71 pin 26), besides LCD_ON on P6_7. Without it the screen
  stays dark. The emulator now checks it.
- The backlight is a TPS61160 on the display unit, dimmed by the sub-CPU's
  PWM (BKLV). The sub-CPU starts that PWM only after the stock power-on
  frames, and SCIF3's TEND reads 1 until software clears it. A wait for TEND
  that did not clear it first ended at once, and no byte went out. The
  emulator's SCIF still reads TEND 0 while sending.

Three things the emulator did not show at first, all now modelled there too:

- Icom's loader, on a POWER switch-on, turns on P8_7's input buffer (PIBC8)
  and waits for the key to be let go. It makes P10_3 an output (LED on) only
  if POWER is still held. The hook therefore drives P10_3 as an output itself
  for every flash, and puts it back. Before, its codes never reached the LED.
  A deep-standby wake-up resets the port registers (`qemu/machine/gpio.c`),
  and a pin in GPIO mode reads 0 in PPR unless its PIBC bit is set.
- SDHI0's card-detect time (see The SD slot). A 50 ms wait never saw the
  card (`qemu/machine/sdhi.c` now waits CTOP's time).
- The deep-standby cancel sources are in DSSSR at `0xFCFF1804`;
  `0xFCFF1802` is DSCTR. The examples armed the wrong register, and a real
  radio switched off by the example program did not wake up again until the
  battery came out. They now switch off as the stock firmware does (main
  image `0x20078278`): L2 cache standby, DSCTR, DSSSR, DSESR, DSFR (read, then
  write 0), GIC CPU interface off, STBCR1. The emulator wakes only on a
  source armed in DSSSR (`qemu/ic705/power.c`).

## Risk on a real radio

The hook is in the bootstrap, the first code the chip runs from flash.
No Icom code runs before it, and the radio has no separate recovery
loader that we know of: the firmware updater is part of the main
firmware.

What can still stop the radio from starting at all is a fault before the
exception vectors are set or in the clean-up itself: clearing the hook's
RAM, reading DSFR, starting the cycle counter. These use only the CPU and
on-chip RAM.

Checked on a real radio: SDPWS high = slot power on, SD_CD low = card in
(5 of 5 reads with a card, 0 without), 20 ms is enough for SD_CD, and the
escape took about 7 s from the press when the hook waited 5 s. The loader's
own wait for the key is short: its LED comes on as POWER goes down. The hook
now waits 0.5 s.
Not measured: the SD clock (assumed P1 = 64 MHz, divider 2 = 32 MHz, as for
the stock firmware, which uses the same divider).

If the radio does not start at all, recovery needs the case opened:
write the SPI flash chip (IS25LP128) with a programmer, use JTAG, or
change the RZ/A1H boot mode pins. A full flash backup (`IC704_ARM.bin`)
can be written back that way.

A program on the card that crashes is not a problem for the hook: switch
on again holding POWER to start the stock firmware.
