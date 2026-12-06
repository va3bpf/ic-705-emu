# Run programs from the SD card

A loader for the IC-705 main CPU (RZ/A1H). It runs from flash, reads
`BOOT.BIN` from the root directory of the SD card into RAM at `0x20100000`
and jumps to it. To try a new program you only change the card, not the
flash. `app/` is an example program for the card.

![The example program, started from the card](screen.png)

## Build and run

```sh
sh examples/sdboot/build.sh
python3 ic705_emu.py examples/sdboot/sdboot.bin --sd examples/sdboot/card.img
```

`build.sh` builds the loader (`sdboot.bin`) and the example program
(`app/app.bin`). It also copies the program onto `card.img` as `BOOT.BIN`,
creating the card first if needed: a 64 MiB FAT32 image.

In `ic705_panel.py`, choose `examples/sdboot/sdboot.bin` as the firmware.
Under "SD card", Browse to `examples\sdboot\card.img` (Local), or enter
`examples/sdboot/card.img` (Remote: a path relative to the emulator
directory on the host).

The loader prints each step on the LCD and on SCIF0. The serial log, or
`nc 127.0.0.1 4511` with `--vnc 11`, shows:

```
IC-705 SD loader

Card: SD, standard capacity
File system: FAT32. Root directory:
  BOOT.BIN      2832 bytes

Loading BOOT.BIN, 2832 bytes, to 0x20100000
Loaded in 2 ms. Starting it.
BOOT.BIN: hello from the SD card
```

## Put your own program on the card

```sh
python3 examples/sdboot/sdcard.py examples/sdboot/card.img my.bin=BOOT.BIN
```

`sdcard.py IMG FILE[=NAME] ...` copies files into the root directory of a
FAT32 card image, replacing files of the same name. It creates the image if
it is missing (`--size` in MiB, a power of two, at least 64). It needs no
loop mount and no root. The card from `ic705_emu.py --sd` works as well,
also after the Icom firmware has written its `IC-705/` folders to it.

## Writing a program for the loader

A program is a flat binary, linked to run at `0x20100000` with its entry
point at the first byte. Copy `app/link.ld` and `app/start.S`.

The loader leaves the CPU like this when it jumps:
- ARM state, supervisor mode, IRQ and FIQ off;
- MMU and caches off;
- OSTM0 free running at 32 MHz;
- SCIF0 set up for 115200 8N1;
- the LCD showing the loader's frame buffer at `0x20900000`.

The program sets its own stack and vectors. It may use all 10 MB of RAM
once its own screen is up; until then, leave the loader's frame buffer
alone.

| Address | Use |
|---|---|
| `0x18000000` | the loader, in flash |
| `0x20000000` | the loader's data |
| `0x20100000` – `0x207FFFFF` | the program, up to 7 MB |
| `0x20900000` | the loader's console frame buffer |
| `0x20A00000` | top of RAM, the loader's stack |

Build with `-mno-unaligned-access`. With the MMU off every access is
strongly ordered, so an unaligned load faults. GCC would otherwise merge
byte loads into halfword or word loads at odd addresses.

## How it fits together

| File | What it does |
|---|---|
| `start.S`, `link.ld` | entry at `0x18000000`, `.data` copied to RAM, `.bss` cleared |
| `sdboot.c` | the steps above, and the error messages |
| `sd.c` | SD and SDHC cards on SDHI0: bring-up (CMD0, 8, ACMD41, CMD2, 3, 7, 16), then CMD17/CMD18 reads. Polled, with the CPU reading `SD_BUF0`; no DMA, no interrupts, 1-bit bus |
| `fat.c` | read-only FAT16/FAT32: first MBR partition (or none), 8.3 names in the root directory, a run of consecutive clusters read in one transfer |
| `console.c` | 60×17 text with `examples/power/font.h`, and the same text on SCIF0 |
| `lib.c` | `memset`, `memcpy` and a small `printf` subset |
| `app/` | the example program: its own screen and an uptime counter |
| `sdcard.py` | puts files on a card image |

1.5 MB loads in about 2 s of emulated time (PIO, 1-bit bus).

Tested in the emulator:
- 64 MiB FAT32 and 4 GiB SDHC cards from `sdcard.py`;
- a 128 MiB FAT16 card from `mkfs.vfat`;
- the card from `ic705_emu.py --sd` after the Icom firmware had used it;
- a fragmented 1.5 MB `BOOT.BIN`, which arrived in RAM byte for byte;
- no card, and a card without `BOOT.BIN`.

## On a real radio

This has only run in the emulator. On real hardware, SDHI0's module clock
(STBCR12) and the SD pin functions would also need setting up, and so would
SCIF0's TxD pin. The emulator models neither, so the code does not do it.
Getting the loader into the radio's flash at all is a separate problem.
