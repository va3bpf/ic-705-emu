/* The loader: code in flash (executed in place), data in the first 1 MB of RAM. */
ENTRY(_start)
MEMORY {
    FLASH (rx)  : ORIGIN = 0x18000000, LENGTH = 1M
    RAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 1M      /* below APP_BASE */
}
SECTIONS {
    .text : { *(.vectors) *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH
    .data : { __data_start = .; *(.data*) . = ALIGN(4); __data_end = .; } > RAM AT > FLASH
    __data_load = LOADADDR(.data);
    .bss (NOLOAD) : { __bss_start = .; *(.bss*) *(COMMON) . = ALIGN(4); __bss_end = .; } > RAM
    /DISCARD/ : { *(.ARM.*) *(.comment) }
}
