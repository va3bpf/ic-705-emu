/* The hook: code in the bootstrap's free flash (0x18005000..0x1800FF00, run in
 * place), variables in RAM nothing uses while the loader runs. */
ENTRY(hook_entry)
MEMORY {
    FLASH (rx) : ORIGIN = 0x18005000, LENGTH = 0xAF00   /* up to 0x1800FF00 */
    RAM  (rw)  : ORIGIN = 0x20900000, LENGTH = 64K
}
SECTIONS {
    .text : { *(.text.entry) *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH
    .data : { *(.data*) } > RAM AT > FLASH
    ASSERT(SIZEOF(.data) == 0, "the hook must not have initialised data")
    .bss (NOLOAD) : { __bss_start = .; *(.bss*) *(COMMON) . = ALIGN(4); __bss_end = .; } > RAM
    /DISCARD/ : { *(.ARM.*) *(.comment) }
}
