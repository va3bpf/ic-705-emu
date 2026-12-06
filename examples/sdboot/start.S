/* Entry at 0x18000000: the RZ/A1H starts the Cortex-A9 here, MMU and caches off.
 * Copy .data to RAM, clear .bss, then main(). */
    .section .vectors, "ax"
    .global _start
_start:
    cpsid if                    @ no interrupts: the loader polls
    ldr sp, =0x20A00000         @ top of the 10 MB on-chip RAM
    ldr r0, =__data_load
    ldr r1, =__data_start
    ldr r2, =__data_end
1:  cmp r1, r2
    ldrlo r3, [r0], #4
    strlo r3, [r1], #4
    blo 1b
    ldr r1, =__bss_start
    ldr r2, =__bss_end
    mov r3, #0
2:  cmp r1, r2
    strlo r3, [r1], #4
    blo 2b
    bl  main
3:  wfi
    b   3b
