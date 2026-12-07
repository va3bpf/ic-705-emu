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
 *                 buffer enabled by the loader). Hold POWER for 0.5 s: the stock
 *                 firmware starts at once.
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
 *   - POWER is not held for 0.5 s;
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
#define PIBC8       REG16(0xFCFE7020)       /* port 8 input buffers, off at reset */
#define PWRK        (1u << 7)               /* P8_7: POWER key, low = pressed */
#define PWRK_DOWN() (!(PPR8 & PWRK))        /* needs PWRK's input buffer on */
#define P10         REG16(0xFCFE3028)       /* output latch of port 10 */
#define PM10        REG16(0xFCFE3328)       /* port 10 direction, input at reset */
#define PMC10       REG16(0xFCFE3428)
#define PWRDS       (1u << 3)               /* P10_3: POWER LED, high = on */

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

#define ESCAPE_MS   500u                    /* the loader hands over at once */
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
    int pmu, port11, sdhi, mmu, key, led;   /* which of the below are saved */
    uint32_t pmcr, pmcnten;
    uint16_t pibc8, p10, pm10, pmc10;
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

/* Why the card was not used: the step that failed and details (see the
 * README's table). Only the diagnostic build (SDHOOK_DIAG) shows them. */
extern int sd_step;
static int why[3];

static uint32_t fail(int stage, int detail, int more)
{
    why[0] = stage;
    why[1] = detail;
    why[2] = more;
    return 0;
}

/* ---- the cycle counter (ticks(), sdboot.h) ---- */

static void pmu_start(void)
{
    uint32_t v;

    __asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(was.pmcr));
    __asm__ volatile("mrc p15, 0, %0, c9, c12, 1" : "=r"(was.pmcnten));
    was.pmu = 1;
    v = was.pmcr | 1u << 3 | 1u << 2 | 1u << 0;  /* D: count every 64 cycles; C: from 0; E */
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

/* ---- the POWER key and the POWER LED, GPIO only ----
 * Both pins are as the chip leaves them at reset (a deep-standby wake-up is a
 * reset too): P8_7's input buffer is off, so PPR8 reads 0 there whatever the
 * key does, and P10_3 is an input, so its latch does not reach the LED. */

static void key_on(void)
{
    was.pibc8 = PIBC8;
    was.key = 1;
    PIBC8 = was.pibc8 | PWRK;
    (void)PIBC8;
}

static void key_restore(void)
{
    if (!was.key)
        return;
    PIBC8 = was.pibc8;
    was.key = 0;
}

/* POWER LED on or off: P10_3 a GPIO output, latch first. */
static void led(int on)
{
    if (!was.led) {
        was.p10 = P10;
        was.pm10 = PM10;
        was.pmc10 = PMC10;
        was.led = 1;
        P10 = was.p10 & ~PWRDS;
        PMC10 = was.pmc10 & ~PWRDS;
        PM10 = was.pm10 & ~PWRDS;
    }
    P10 = on ? P10 | PWRDS : P10 & ~PWRDS;
}

static void led_restore(void)
{
    if (!was.led)
        return;
    PM10 = was.pm10;                        /* an input again first */
    P10 = was.p10;
    PMC10 = was.pmc10;
    was.led = 0;
}

static void __attribute__((unused)) flash(uint32_t on_ms, uint32_t off_ms)    /* diagnostic build */
{
    led(1);
    delay_ms(on_ms);
    led(0);
    delay_ms(off_ms);
}

/* ---- POWER escape ---- */

/* POWER held for ESCAPE_MS from now: skip the SD card. Icom's loader waits
 * for the key to be let go only briefly (on a radio the LED it lights at the
 * end of that wait comes on as POWER goes down), so the key is still down
 * here after a short press too: let go within ESCAPE_MS means the card.
 * Also ends, as an escape, if the counter stood still: a pin stuck low
 * starts the stock firmware. */
static int escape_requested(void)
{
    uint32_t t0 = ticks();

    delay_ms(1);                            /* input buffer just switched on */
    for (uint32_t n = 0; PWRK_DOWN(); n++) {
        if (ticks() - t0 >= ESCAPE_MS * TICKS_PER_MS || n >= 400000000u)
            return 1;                       /* no flashes: no time lost */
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

/* Power the slot and read its card-detect pin as a GPIO, five times 1 ms
 * apart: how often it read low. Never low means no card; otherwise SDHI0's
 * own card detect decides (sd_init), as in the stock firmware. On a real
 * radio: 5 of 5 with a card, 0 without. */
static int slot_power_on(void)
{
    int low = 0;

    port11_save();
    P11 = was.p | SDPWS;                    /* latch high first, ... */
    PM11 = was.pm & ~SDPWS;                 /* ... then drive: slot power on */
    PIBC11 = was.pibc | SD_CD;              /* read SD_CD as a GPIO input */
    delay_ms(POWER_UP_MS);
    for (int i = 0; i < 5; i++) {
        low += !(PPR11 & SD_CD);
        delay_ms(1);
    }
    return low;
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
    int r;

    if ((r = sd_init()))
        return fail(2, sd_step, -r);
    if ((r = fat_mount()))
        return fail(3, -r, 0);
    if ((r = fat_find_in(0, "IC-705", 1, &dir, &dir_size)))
        return fail(4, -r, 0);
    if ((r = fat_find_in(dir, "BOOT.BIN", 0, &cluster, &size)))
        return fail(5, -r, 0);
    if (size < 512 + 4)
        return fail(6, 1, 0);

    /* read the header sector alone first, into this hook's own RAM */
    {
        static uint8_t first[512] __attribute__((aligned(4)));

        if (fat_load(cluster, 512, first, sizeof first))
            return fail(6, 2, 0);
        h = (const struct boot_header *)first;
        if (memcmp_bytes(h->magic, "IC705SDB", 8) || h->version != 1 ||
            crc32(0, first, 28) != h->header_crc)
            return fail(6, 3, 0);
        if (h->size != size - 512 || h->load & 511 || h->load < LOAD_MIN + 512 ||
            h->load > LOAD_MAX || h->size > LOAD_MAX - h->load ||
            h->entry < h->load || h->entry >= h->load + h->size || h->entry & 3)
            return fail(6, 4, 0);
        dest = (uint8_t *)(h->load - 512);
        room = LOAD_MAX - (h->load - 512);
    }
    if (fat_load(cluster, size, dest, room))
        return fail(7, 1, 0);
    h = (const struct boot_header *)dest;               /* the copy loaded with it */
    if (crc32(0, dest + 512, h->size) != h->image_crc)
        return fail(7, 2, 0);
    return h->entry;
}

/* SDHOOK_DIAG: blink why[] on the POWER LED, twice: each number as that many
 * short flashes, a pause between numbers, a longer one between the rounds.
 * Needs the cycle counter running (before pmu_restore). */
static void show_why(void)
{
#ifdef SDHOOK_DIAG
    for (int round = 0; round < 2 && why[0]; round++) {
        for (int k = 0; k < 3 && why[k] > 0; k++) {
            for (int i = 0; i < why[k] && i < 15; i++)
                flash(250, 350);
            delay_ms(1200);
        }
        delay_ms(2000);
    }
#endif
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
    led_restore();
    key_restore();
    pmu_restore();
}

/* hook.S: an exception happened while the hook ran. */
void sdhook_fault(void)
{
    fail(8, 0, 0);
    show_why();
    restore_all();
}

int sdhook_main(void)
{
    uint32_t entry;
    int low;

#ifdef SDHOOK_DIAG
    /* Two short flashes if this was not a POWER switch-on. */
    pmu_start();
    if (!(DSFR & DSFR_PWRK)) {
        flash(200, 300);
        flash(200, 300);
        restore_all();
        return 0;
    }
#else
    if (!(DSFR & DSFR_PWRK))
        return 0;                           /* not switched on with POWER */
    pmu_start();
#endif
    key_on();
    if (escape_requested()) {               /* first: the stock firmware at once */
        restore_all();
        return 0;
    }
#ifdef SDHOOK_DIAG
    /* The hook runs and goes for the card: LED on for 3 s by the cycle
     * counter (time it: longer means the CPU clock is slower than
     * TICKS_PER_SEC assumes). */
    flash(3000, 1500);
#endif
    low = slot_power_on();
    if (low == 0) {                         /* SD_CD never low: no card */
        fail(1, 1, 0);
        show_why();
        restore_all();
        return 0;
    }
    sdhi_on();
    map_peripherals();
    entry = load_program();
    if (entry) {
        led_restore();
        key_restore();
        start_program(entry);               /* slot, SDHI0 and pins stay on for it */
    }
    sd_stop();
    show_why();
    restore_all();
    return 0;
}
