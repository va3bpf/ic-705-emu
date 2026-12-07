/* Entry of the SD-boot hook, at flash 0x18005000 (bootstrap 0x5000).
 *
 * The stock loader (copied to RAM 0x20004000) calls its slot-select +
 * decompress function with `bl 0x200045F4` at 0x20004944. make_dat.py turns
 * that into `bl 0x200049BC`, an 8-byte stub appended to the loader copy that
 * jumps here with lr still pointing back into the loader (0x20004948).
 *
 * sdhook_main() only returns when the stock firmware should start; then this
 * tail-calls the original 0x200045F4 exactly as the loader would have.
 *
 * Safety net: while the hook runs, VBAR points at hook_vectors. Any exception
 * (an abort on a peripheral access, an undefined instruction, ...) goes back
 * to the loader's mode and stack as they were at entry, lets sdhook_fault()
 * put the hardware back, and starts the stock firmware. A second exception
 * inside sdhook_fault() skips it and starts the stock firmware at once. */
    .syntax unified
    .cpu cortex-a9
    .arm

#define STOCK_DECOMPRESS 0x200045F4

    .section .text.entry, "ax"
    .global hook_entry
hook_entry:
    push    {r4-r12, lr}            @ 10 registers: sp stays 8-byte aligned
    ldr     r0, =__bss_start        @ zero this hook's RAM first: the saved
    ldr     r1, =__bss_end          @ state below lives there
    mov     r2, #0
1:  cmp     r0, r1
    strlo   r2, [r0], #4
    blo     1b
    ldr     r0, =saved
    str     sp, [r0, #0]            @ saved.sp
    mrs     r1, cpsr
    str     r1, [r0, #4]            @ saved.cpsr
    mrc     p15, 0, r1, c12, c0, 0
    str     r1, [r0, #8]            @ saved.vbar (the bootstrap's, 0x18000000)
    ldr     r1, =hook_vectors
    mcr     p15, 0, r1, c12, c0, 0
    isb
    bl      sdhook_main
stock:
    ldr     r0, =saved
    ldr     r1, [r0, #8]
    mcr     p15, 0, r1, c12, c0, 0  @ the loader's exception vectors again
    isb
    pop     {r4-r12, lr}
    ldr     ip, =STOCK_DECOMPRESS   @ stock: select the image slot, decompress main
    bx      ip                      @ returns to the loader through lr

/* Every exception lands here, in whatever mode it entered. */
fault:
    ldr     r0, =saved
    ldr     r1, [r0, #4]
    msr     cpsr_c, r1              @ the loader's mode, IRQ/FIQ masks as they were
    ldr     sp, [r0, #0]            @ and its stack at hook entry
    ldr     r1, [r0, #12]           @ saved.faulted
    cmp     r1, #0
    bne     stock                   @ faulted again while cleaning up
    mov     r1, #1
    str     r1, [r0, #12]
    bl      sdhook_fault
    b       stock
    .ltorg

    .balign 32
hook_vectors:
    .rept 8
    b       fault
    .endr

/* void start_program(uint32_t entry): never returns.
 * The loader runs with the MMU and caches on (its own identity map); hand the
 * program the state the loader gives the stock firmware: clean the data cache
 * with the loader's own routine (0x20004730: set/way clean, as it does before
 * jumping to main), then MMU, caches and branch prediction off. The
 * bootstrap's exception vectors again: the program sets its own. */
    .global start_program
start_program:
    cpsid   if
    mov     r4, r0
    ldr     r0, =saved
    ldr     r1, [r0, #8]
    mcr     p15, 0, r1, c12, c0, 0
    isb
    ldr     ip, =0x20004730         @ loader: clean the data cache by set/way
    blx     ip
    mrc     p15, 0, r0, c1, c0, 0   @ SCTLR
    bic     r0, r0, #0x1000         @ I
    bic     r0, r0, #0x0800         @ Z
    bic     r0, r0, #0x0004         @ C
    bic     r0, r0, #0x0001         @ M
    mcr     p15, 0, r0, c1, c0, 0
    dsb
    isb
    mov     r0, #0
    mcr     p15, 0, r0, c7, c5, 0   @ ICIALLU
    mcr     p15, 0, r0, c7, c5, 6   @ BPIALL
    dsb
    isb
    bx      r4
    .ltorg
