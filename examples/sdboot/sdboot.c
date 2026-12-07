/*
 * SD-card program loader for the IC-705 main CPU (RZ/A1H), run from flash.
 *
 *   power on -> bring up the card -> mount FAT16/FAT32 -> load BOOT.BIN from
 *   the root directory to 0x20100000 -> jump to its first byte
 *
 * Every step is shown on the LCD and on SCIF0. The program is entered in ARM
 * state, supervisor mode, interrupts off, MMU and caches off; it sets its own
 * stack and may use all RAM except the loader's console frame buffer while it
 * is still on screen (see sdboot.h for the map). app/ is an example program.
 */
#include "sdboot.h"

#define OSTM0_TS  REG8(0xFCFEC014)
#define OSTM0_TT  REG8(0xFCFEC018)
#define OSTM0_CTL REG8(0xFCFEC020)

static const char *error_text(int e)
{
    switch (e) {
    case E_NOCARD:   return "no SD card";
    case E_TIMEOUT:  return "the card did not answer in time";
    case E_CARD:     return "the card reported an error";
    case E_BUSY:     return "the SD controller stayed busy";
    case E_UNUSABLE: return "the card did not finish power-up";
    case E_NOFS:     return "no FAT16/FAT32 file system on the card";
    case E_FAT12:    return "FAT12 is not supported";
    case E_NOFILE:   return "BOOT.BIN is not in the card's root directory";
    case E_TOOBIG:   return "BOOT.BIN is larger than 7 MB";
    case E_CHAIN:    return "BOOT.BIN's cluster chain is broken";
    case E_EMPTY:    return "BOOT.BIN is empty";
    default:         return "unknown error";
    }
}

static void __attribute__((noreturn)) fail(int e)
{
    say_colour(C_ERROR);
    say("Error: %s.\n", error_text(e));
    say_colour(C_TEXT);
    say("Fix the card and reset.\n");
    for (;;)
        __asm__ volatile("wfi");
}

static void __attribute__((noreturn)) start_program(void)
{
    /* the program was written as data: make sure the CPU fetches it fresh */
    __asm__ volatile("dsb\n\t"
                     "mcr p15, 0, %0, c7, c5, 0\n\t"    /* ICIALLU */
                     "mcr p15, 0, %0, c7, c5, 6\n\t"    /* BPIALL */
                     "dsb\n\t"
                     "isb" : : "r"(0) : "memory");
    ((void (*)(void))APP_BASE)();
    for (;;)
        ;
}

int main(void)
{
    uint32_t cluster, size, t0;
    int r;

    REG8(0xFCFE0428) &= ~0x02;          /* STBCR5: OSTM0's clock, stopped after reset */
    (void)REG8(0xFCFE0428);
    OSTM0_TT = 1;
    OSTM0_CTL = 0x02;                   /* free running, no interrupt */
    OSTM0_TS = 1;
    console_init();
    sd_board_on();

    say_colour(C_HEAD);
    say("IC-705 SD loader\n\n");
    say_colour(C_TEXT);

    if (!sd_card_present()) {
        say("No SD card. Insert one...\n");
        while (!sd_card_present())
            ;
    }
    if ((r = sd_init()))
        fail(r);
    say("Card: %s\n", sd_is_sdhc() ? "SDHC/SDXC" : "SD, standard capacity");

    if ((r = fat_mount()))
        fail(r);
    say("File system: %s. Root directory:\n", fat_type());
    fat_list();

    if ((r = fat_find("BOOT.BIN", &cluster, &size)))
        fail(r);
    say("\nLoading BOOT.BIN, %u bytes, to 0x%08x\n", (unsigned)size, (unsigned)APP_BASE);
    t0 = ticks();
    if ((r = fat_load(cluster, size, (uint8_t *)APP_BASE, APP_END - APP_BASE)))
        fail(r);
    say_colour(C_OK);
    say("Loaded in %u ms. Starting it.\n", (unsigned)((ticks() - t0) / TICKS_PER_MS));
    start_program();
}
