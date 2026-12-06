/* A program for the SD loader: everything in RAM from 0x20100000, the entry
 * point first. objcopy -O binary gives the file to put on the card. */
ENTRY(_start)
MEMORY { RAM (rwx) : ORIGIN = 0x20100000, LENGTH = 7M }
SECTIONS {
    .text : { KEEP(*(.text.start)) *(.text*) *(.rodata*) . = ALIGN(4); } > RAM
    .data : { *(.data*) . = ALIGN(4); } > RAM
    .bss (NOLOAD) : { __bss_start = .; *(.bss*) *(COMMON) . = ALIGN(4); __bss_end = .; } > RAM
    /DISCARD/ : { *(.ARM.*) *(.comment) }
}
