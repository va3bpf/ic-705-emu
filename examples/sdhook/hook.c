/*
 * SD-boot hook for the IC-705 loader: start a program from the SD card when
 * one is there, otherwise the stock firmware, unchanged.
 *
 * Runs in the stock loader, after it has set the clocks, put the SPI flash in
 * fast read mode and handled the deep-standby wake-up, and before it
 * decompresses the main image (hook.S). Interrupts are off; the MMU and caches
 * are on, through the loader's identity map. Nothing outside the CPU has been
 * set up for the SD card: SDHI0's module clock is stopped, its pins are
 * plain inputs and the slot has no power.
 *
 * The two ways back to the stock firmware use as little as possible, and
 * nothing the other one uses beyond the CPU itself:
 *   POWER escape  the CPU's cycle counter and the POWER pin (P8_7, its input
 *                 buffer enabled by the loader). Hold POWER for 5 s: the POWER
 *                 LED blinks three times and the stock firmware starts.
 *   no card       the cycle counter and two GPIO pins: the slot's power switch
 *                 (P11_3) and its card-detect switch (P11_4). No SD
 *                 controller, no MMU change.
 * Only with a card detected does the hook start SDHI0. Every loop in that
 * part ends on a time limit and on a count limit, every failure puts the
 * hardware back as it was, and any exception (hook.S) does the same through
 * sdhook_fault() and starts the stock firmware.
 *
 * Boots \IC-705\BOOT.BIN only when ALL of these hold:
 *   - the radio was switched on with POWER (deep-standby wake-up, DSFR bit 10);
 *   - POWER is not held for 5 s;
 *   - the card-detect switch says a card is in;
 *   - the card initialises and holds FAT16/FAT32;
 *   - \IC-705\BOOT.BIN exists and its 512-byte header (mkboot.py) is valid:
 *     magic, version, header CRC, load range, entry inside the image, and the
 *     CRC32 of the whole image.
 * The file is loaded to load - 512 (header first), then the CPU jumps to the
 * entry in ARM state, IRQ/FIQ off, MMU/caches off, the slot powered and SDHI0
 * initialised. The program sets its own stack, timers and everything else.
 */
#include "sdboot.h"

#define DSFR        REG16(0xFCFF1808)
#define DSFR_PWRK   (1u << 10)
#define PPR8        REG16(0xFCFE3220)       /* pin levels of port 8 */
#define PWRK_DOWN() (!(PPR8 & (1u << 7)))   /* P8_7, low = pressed */
#define P10         REG16(0xFCFE3028)       /* output latch of port 10 */
#define PWRDS       (1u << 3)               /* P10_3: POWER LED */

/* Port 11 (service manual MAIN UNIT 6/8, IC701): P11_3 SDPWS, high = slot
 * power on (Q801/Q802); P11_4 SD_CD, low = card in, pulled up to the slot's
 * own 3.3 V; P11_5 to P11_11 SD_WP, D1, D0, CLK, CMD, D3, D2. */
#define P11         REG16(0xFCFE302C)
#define PPR11       REG16(0xFCFE322C)
#define PM11        REG16(0xFCFE332C)
#define PMC11       REG16(0xFCFE342C)
#define PFC11       REG16(0xFCFE352C)
#define PFCE11      REG16(0xFCFE362C)
#define PFCAE11     REG16(0xFCFE3A2C)
#define PIBC11      REG16(0xFCFE702C)
#define PBDC11      REG16(0xFCFE712C)
#define PIPC11      REG16(0xFCFE722C)
#define SDPWS       (1u << 3)
#define SD_CD       (1u << 4)

#define STBCR12     REG8(0xFCFE0444)

#define ESCAPE_MS   5000u
#define POWER_UP_MS 20u                     /* slot 3.3 V and SD_CD settle */

#define LOAD_MIN    0x20010000u             /* above the loader (0x20004000..) */
#define LOAD_MAX    0x20800000u             /* below the loader's stack (0x2084B000) */

struct boot_header {                        /* mkboot.py writes it, little-endian */
    char magic[8];                          /* "IC705SDB" */
    uint32_t version;                       /* 1 */
    uint32_t load;                          /* where the image's first byte goes */
    uint32_t size;                          /* image bytes after the header */
    uint32_t entry;                         /* absolute, inside the image */
    uint32_t image_crc;                     /* CRC-32 (zlib) of the image */
    uint32_t header_crc;                    /* CRC-32 of the 28 bytes above */
};

/* hook.S: sp, cpsr and VBAR at entry, and whether a fault is being handled */
struct saved { uint32_t sp, cpsr, vbar, faulted; };
struct saved saved;

void start_program(uint32_t entry) __attribute__((noreturn));

/* What the hook changed, so that it can put it back. */
static struct {
    int pmu, port11, sdhi, mmu;             /* which of the below are saved */
    uint32_t pmcr, pmcnten;
    uint16_t p, pm, pmc, pfc, pfce, pfcae, pibc, pbdc, pipc;
    uint8_t stbcr12;
    volatile uint32_t *ttb;
    uint32_t ttb_entry;
} was;

/* fat.c's directory listing prints; the hook has no console */
void say(const char *fmt, ...)
{
    (void)fmt;
}

/* ---- the cycle counter (ticks(), sdboot.h) ---- */

static void pmu_start(void)
{
    uint32_t v;

    __asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(was.pmcr));
    __asm__ volatile("mrc p15, 0, %0, c9, c12, 1" : "=r"(was.pmcnten));
    was.pmu = 1;
    v = was.pmcr | 1u << 3 | 1u << 0;       /* D: count every 64 cycles; E */
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 0" : : "r"(v));
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 1" : : "r"(1u << 31));  /* PMCCNTR on */
    __asm__ volatile("isb");
}

static void pmu_restore(void)
{
    if (!was.pmu)
        return;
    if (!(was.pmcnten & 1u << 31))
        __asm__ volatile("mcr p15, 0, %0, c9, c12, 2" : : "r"(1u << 31));  /* off again */
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 0" : : "r"(was.pmcr));
    __asm__ volatile("isb");
    was.pmu = 0;
}

/* Wait @ms, ending also after a count of loops (see sd.c's POLL_LIMIT). */
static void delay_ms(uint32_t ms)
{
    uint32_t t0 = ticks();

    for (uint32_t n = 0; ticks() - t0 < ms * TICKS_PER_MS && n < ms * 100000u; n++)
        __asm__ volatile("" ::: "memory");
}

/* ---- POWER escape ---- */

/* POWER held for ESCAPE_MS from now: skip the SD card. Also ends, as an
 * escape, if the counter stood still: a pin stuck low starts the stock
 * firmware. */
static int escape_requested(void)
{
    uint32_t t0 = ticks();

    for (uint32_t n = 0; PWRK_DOWN(); n++) {
        if (ticks() - t0 >= ESCAPE_MS * TICKS_PER_MS || n >= 400000000u) {
            uint16_t led = P10 & PWRDS;

            for (int i = 0; i < 3; i++) {   /* acknowledge: three blinks */
                P10 = (P10 & ~PWRDS) | (led ^ PWRDS);
                delay_ms(150);
                P10 = (P10 & ~PWRDS) | led;
                delay_ms(150);
            }
            return 1;
        }
    }
    return 0;
}

/* ---- the slot: power and card detect, GPIO only ---- */

static void port11_save(void)
{
    was.p = P11;
    was.pm = PM11;
    was.pmc = PMC11;
    was.pfc = PFC11;
    was.pfce = PFCE11;
    was.pfcae = PFCAE11;
    was.pibc = PIBC11;
    was.pbdc = PBDC11;
    was.pipc = PIPC11;
    was.port11 = 1;
}

/* Pins back to the saved setting, peripheral mode off first (the manual's
 * order for leaving a function), then the slot's power. */
static void port11_restore(void)
{
    if (!was.port11)
        return;
    PMC11 = was.pmc;
    PIPC11 = was.pipc;
    PFC11 = was.pfc;
    PFCE11 = was.pfce;
    PFCAE11 = was.pfcae;
    PBDC11 = was.pbdc;
    PIBC11 = was.pibc;
    PM11 = was.pm;                          /* SDPWS an input again: slot off */
    P11 = was.p;
    was.port11 = 0;
}

/* Power the slot and read its card-detect switch: 1 if a card is in. */
static int card_in_slot(void)
{
    int low = 0;

    port11_save();
    P11 = was.p | SDPWS;                    /* latch high first, ... */
    PM11 = was.pm & ~SDPWS;                 /* ... then drive: slot power on */
    PIBC11 = was.pibc | SD_CD;              /* read SD_CD as a GPIO input */
    delay_ms(POWER_UP_MS);
    for (int i = 0; i < 5; i++) {           /* low five times, 1 ms apart */
        low += !(PPR11 & SD_CD);
        delay_ms(1);
    }
    return low == 5;
}

/* ---- SDHI0: module clock, pins, MMU ---- */

static void sdhi_on(void)
{
    was.stbcr12 = STBCR12;
    was.sdhi = 1;
    sd_board_on();                          /* slot power (on already), clock, pins */
}

static void sdhi_off(void)
{
    if (!was.sdhi)
        return;
    STBCR12 = was.stbcr12;
    (void)STBCR12;
    was.sdhi = 0;
}

/*
 * The loader's identity page table maps flash, RAM, the SPI flash controller
 * and 0xFCF00000.. only. SDHI0 (0xE804E000) sits in the unmapped 0xE8000000
 * megabyte: map that one section like the loader's other peripheral sections
 * (0xC12: strongly ordered, no execute) while the hook needs it.
 */
#define SECT_E8     (0xE8000000u >> 20)
#define SECT_DEV    0xC12u

static void tlb_sync(volatile uint32_t *entry)
{
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 1\n\t"   /* DCCMVAC: the entry to memory */
                     "dsb\n\t"
                     "mcr p15, 0, %1, c8, c7, 0\n\t"    /* TLBIALL */
                     "dsb\n\t"
                     "isb" : : "r"(entry), "r"(0) : "memory");
}

static void map_peripherals(void)
{
    uint32_t sctlr, ttbr0;

    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
    if (!(sctlr & 1))
        return;                             /* MMU off: nothing to map */
    __asm__ volatile("mrc p15, 0, %0, c2, c0, 0" : "=r"(ttbr0));
    was.ttb = (volatile uint32_t *)(ttbr0 & ~0x3FFFu);
    was.ttb_entry = was.ttb[SECT_E8];
    was.mmu = 1;
    was.ttb[SECT_E8] = 0xE8000000u | SECT_DEV;
    tlb_sync(&was.ttb[SECT_E8]);
}

static void unmap_peripherals(void)
{
    if (!was.mmu)
        return;
    was.ttb[SECT_E8] = was.ttb_entry;
    tlb_sync(&was.ttb[SECT_E8]);
    was.mmu = 0;
}

/* ---- the program on the card ---- */

static int memcmp_bytes(const char *a, const char *b, uint32_t n)
{
    while (n--)
        if (*a++ != *b++)
            return 1;
    return 0;
}

static uint32_t crc32(uint32_t crc, const uint8_t *p, uint32_t n)
{
    static const uint32_t t[16] = {
        0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4,
        0x4DB26158, 0x5005713C, 0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C,
        0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C,
    };

    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ t[crc & 15];
        crc = (crc >> 4) ^ t[crc & 15];
    }
    return ~crc;
}

/* Load and check \IC-705\BOOT.BIN; return its entry, or 0. */
static uint32_t load_program(void)
{
    uint32_t dir, dir_size, cluster, size, room;
    const struct boot_header *h;
    uint8_t *dest;

    if (sd_init() || fat_mount())
        return 0;
    if (fat_find_in(0, "IC-705", 1, &dir, &dir_size) ||
        fat_find_in(dir, "BOOT.BIN", 0, &cluster, &size))
        return 0;
    if (size < 512 + 4)
        return 0;

    /* read the header sector alone first, into this hook's own RAM */
    {
        static uint8_t first[512] __attribute__((aligned(4)));

        if (fat_load(cluster, 512, first, sizeof first))
            return 0;
        h = (const struct boot_header *)first;
        if (memcmp_bytes(h->magic, "IC705SDB", 8) || h->version != 1 ||
            crc32(0, first, 28) != h->header_crc)
            return 0;
        if (h->size != size - 512 || h->load & 511 || h->load < LOAD_MIN + 512 ||
            h->load > LOAD_MAX || h->size > LOAD_MAX - h->load ||
            h->entry < h->load || h->entry >= h->load + h->size || h->entry & 3)
            return 0;
        dest = (uint8_t *)(h->load - 512);
        room = LOAD_MAX - (h->load - 512);
    }
    if (fat_load(cluster, size, dest, room))
        return 0;
    h = (const struct boot_header *)dest;               /* the copy loaded with it */
    if (crc32(0, dest + 512, h->size) != h->image_crc)
        return 0;
    return h->entry;
}

/* ---- putting it all back ---- */

/* Everything the hook changed, back as the loader left it. Registers of the
 * SD controller itself are left alone: stopping its module clock is enough,
 * and the stock firmware resets it before use. */
static void restore_all(void)
{
    unmap_peripherals();
    sdhi_off();
    port11_restore();
    pmu_restore();
}

/* hook.S: an exception happened while the hook ran. */
void sdhook_fault(void)
{
    restore_all();
}

int sdhook_main(void)
{
    uint32_t entry;

    if (!(DSFR & DSFR_PWRK))
        return 0;                           /* not switched on with POWER */
    pmu_start();
    if (escape_requested() || !card_in_slot()) {
        restore_all();
        return 0;
    }
    sdhi_on();
    map_peripherals();
    entry = load_program();
    if (entry)
        start_program(entry);               /* slot, SDHI0 and pins stay on for it */
    sd_stop();
    restore_all();
    return 0;
}
