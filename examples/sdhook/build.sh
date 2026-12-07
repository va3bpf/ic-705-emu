#!/bin/sh
# Build hook.bin (the SD-boot hook), BOOT.BIN (examples/sdboot/app wrapped with
# its header) and, given an official package, the patched package:
#   sh examples/sdhook/build.sh [firmware/705E140.dat]
set -e
cd "$(dirname "$0")"
CFLAGS="-mcpu=cortex-a9 -marm -O2 -ffreestanding -nostdlib -fno-tree-loop-distribute-patterns
        -mno-unaligned-access -Wall -I../sdboot"

arm-none-eabi-gcc $CFLAGS -DSDBOOT_PMU_TICKS -fstack-usage -T link.ld hook.S hook.c ../sdboot/sd.c ../sdboot/fat.c ../sdboot/lib.c \
    -lgcc -o hook.elf
arm-none-eabi-objcopy -O binary -j .text hook.elf hook.bin
ls -l hook.bin

sh ../sdboot/build.sh >/dev/null                 # app/app.bin
python3 mkboot.py ../sdboot/app/app.bin BOOT.BIN

if [ -n "$1" ]; then
    python3 make_dat.py "../../$1" hook.bin 705SDB40.dat
fi
