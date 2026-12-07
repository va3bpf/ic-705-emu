#!/bin/sh
# Build sdboot.bin (the loader, flashed at 0x18000000), app/app.bin (a program
# for the card) and card.img: a 64 MiB FAT32 SD card image with app.bin on it
# as BOOT.BIN. Run: python3 ic705_emu.py examples/sdboot/sdboot.bin --sd examples/sdboot/card.img
set -e
cd "$(dirname "$0")"
# -mno-unaligned-access: with the MMU off every access is strongly ordered and
# an unaligned one faults, so GCC must not merge byte loads (FAT fields sit at
# odd offsets)
CFLAGS="-mcpu=cortex-a9 -marm -O2 -ffreestanding -nostdlib -fno-tree-loop-distribute-patterns
        -mno-unaligned-access -Wall -I../power"

arm-none-eabi-gcc $CFLAGS -T link.ld start.S sdboot.c sd.c fat.c console.c lib.c -lgcc \
    -o sdboot.elf
arm-none-eabi-objcopy -O binary sdboot.elf sdboot.bin

arm-none-eabi-gcc $CFLAGS -T app/link.ld app/start.S app/app.c app/lcd.c -lgcc -o app/app.elf
arm-none-eabi-objcopy -O binary app/app.elf app/app.bin

python3 sdcard.py card.img app/app.bin=BOOT.BIN
ls -l sdboot.bin app/app.bin
