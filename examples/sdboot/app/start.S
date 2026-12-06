/* Entry: the first byte of BOOT.BIN, at 0x20100000. The loader jumps here in
 * ARM state with interrupts off and the MMU and caches off. Set a stack,
 * clear .bss, then main(). */
    .section .text.start, "ax"
    .global _start
_start:
    ldr sp, =0x20A00000         @ top of RAM; the loader is done with it
    ldr r1, =__bss_start
    ldr r2, =__bss_end
    mov r3, #0
1:  cmp r1, r2
    strlo r3, [r1], #4
    blo 1b
    bl  main
2:  wfi
    b   2b
