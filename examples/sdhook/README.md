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
- POWER is not held for 5 s. Holding it is the escape: the POWER LED
  blinks three times and the stock firmware starts;
- the slot's card-detect switch says a card is in;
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
- SDHI0's module clocks are stopped (STBCR12 bits 3:2);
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

## Tested in the emulator

The emulator models the slot as described above: SDPWS powers the card,
SD_CD follows the power and the card, and STBCR12 stops SDHI0 at reset
(`qemu/machine/sdhi.c`, `qemu/ic705/board.c`). With that model the first
version of this hook, which did none of this, never found the card.

The emulator's cycle counter runs at 1 GHz, not 384 MHz, so there every
time is 2.6 times shorter: the POWER escape takes about 2 s. Tests switch
the radio on with a short press (`ic705_emu.py --press 0.5`).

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

An earlier version of the hook was also installed through the updater and
removed again by installing `705E140.dat`: the bootstrap MD5 was the stock
value again.

## Risk on a real radio

The hook is in the bootstrap, the first code the chip runs from flash.
No Icom code runs before it, and the radio has no separate recovery
loader that we know of: the firmware updater is part of the main
firmware.

What can still stop the radio from starting at all is a fault before the
exception vectors are set or in the clean-up itself: clearing the hook's
RAM, reading DSFR, starting the cycle counter. These use only the CPU and
on-chip RAM.

Assumptions not checked on a real radio:

- the CPU runs at 384 MHz. At another speed the escape takes longer or
  shorter: the LED blinks when it has happened;
- the reading of the schematic: SDPWS high = power on, SD_CD low = card in.
  If either is wrong, no program is started from the card; the stock
  firmware still starts (with a wrong SD_CD, after the SD time-outs);
- the slot power-up time (20 ms) is enough for SD_CD.

If the radio does not start at all, recovery needs the case opened:
write the SPI flash chip (IS25LP128) with a programmer, use JTAG, or
change the RZ/A1H boot mode pins. A full flash backup (`IC704_ARM.bin`)
can be written back that way.

A program on the card that crashes is not a problem for the hook: switch
on again holding POWER to start the stock firmware.
