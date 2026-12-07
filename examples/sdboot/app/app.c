/* Example program for the card: copy app.bin to \IC-705\BOOT.BIN.
 *
 * It runs from RAM at 0x20100000 and uses only what works whoever started it
 * (examples/sdhook on a real radio, or the sdboot loader):
 *
 *   - timing: the CPU's own cycle counter. Peripheral timers such as OSTM0
 *     have their module clocks stopped after reset, and nothing here starts
 *     them;
 *   - the POWER LED (PWRDS, P10_3) blinks once a second while it runs: on a
 *     real radio this is the sign that the program came from the card, since
 *     the screen is not set up (see below);
 *   - POWER held for 1 s switches off as the stock firmware does: LED off,
 *     PWRS low, the CPU into deep standby with only POWER to wake it. The next
 *     press starts the radio again through the hook: a short press runs this
 *     program again, holding POWER starts the stock firmware.
 *
 * It also draws a screen into a frame buffer at 0x20800000 and points VDC5
 * graphics plane 0 at it. The emulator shows that plane as it is. A real
 * radio does not: its LCD also needs the supply rails (PWRS), the VDC5 pixel
 * clock, timings and pins, and the backlight, which the sub-CPU drives. None
 * of that is done here. There is no serial output either: SCIF0's clock is
 * off too, and waiting for it would hang. */
#include <stdint.h>
#include "font.h"                       /* examples/power/font.h */

#define REG8(a)  (*(volatile uint8_t *)(a))
#define REG16(a) (*(volatile uint16_t *)(a))
#define REG32(a) (*(volatile uint32_t *)(a))

#define LCD_W 480
#define LCD_H 272
#define FB ((volatile uint16_t *)0x20800000)
#define GR0(off) REG32(0xFCFF7600u + (off))
#define RGB(r, g, b) (uint16_t)(((r) >> 3) << 11 | ((g) >> 2) << 5 | (b) >> 3)

/* The cycle counter counts every 64 CPU cycles (PMCR.D). The CPU runs at
 * 384 MHz on the radio. QEMU's counter runs at 1 GHz, so in the emulator
 * every time here is about 2.6 times shorter. */
#define TICKS_PER_SEC 6000000u

#define STBCR1   REG8(0xFCFE0020)       /* bits 7:6 = STBY, DEEP */
#define DSCTR    REG8(0xFCFF1802)       /* deep-standby control: EBUSKEEPE, RAMBOOT */
#define DSSSR    REG16(0xFCFF1804)      /* deep-standby cancel sources */
#define DSESR    REG16(0xFCFF1806)      /* their edges: 0 falling */
#define DSFR     REG16(0xFCFF1808)      /* deep-standby cancel factor */
#define ICCICR   REG32(0xE8202000)      /* GIC CPU interface control */
#define L2_POWER_CTRL REG32(0x3FFFFF80) /* PL310 power control */
#define DSFR_PWRK (1u << 10)

#define PPR8     REG16(0xFCFE3220)      /* port 8 pin levels */
#define PIBC8    REG16(0xFCFE7020)      /* port 8 input buffers */
#define PWRK     (1u << 7)              /* P8_7: POWER key, low = pressed */

#define P7       REG16(0xFCFE301C)
#define P10      REG16(0xFCFE3028)
#define P11      REG16(0xFCFE302C)
#define PM10     REG16(0xFCFE3328)
#define PWRS     (1u << 15)             /* P7_15: the radio's supply rails */
#define PWRDS    (1u << 3)              /* P10_3: POWER LED, high = on */
#define SDPWS    (1u << 3)              /* P11_3: SD slot power */

#define BG     RGB(40, 16, 56)
#define PANEL  RGB(72, 32, 104)
#define YELLOW RGB(255, 220, 0)
#define WHITE  RGB(230, 230, 230)
#define GREY   RGB(190, 170, 210)

static void pmu_start(void)
{
    uint32_t pmcr;

    __asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(pmcr));
    pmcr |= 1u << 0 | 1u << 3;          /* E: enable, D: count every 64 cycles */
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 0" :: "r"(pmcr));
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 1" :: "r"(1u << 31));    /* PMCNTENSET: cycle counter */
    __asm__ volatile("isb");
}

static uint32_t ticks(void)
{
    uint32_t v;

    __asm__ volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(v));
    return v;
}

static int power_down(void)
{
    return !(PPR8 & PWRK);
}

static void led(int on)
{
    if (on)
        P10 |= PWRDS;
    else
        P10 &= ~PWRDS;
    PM10 &= ~PWRDS;                     /* output */
}

static void fill(int x, int y, int w, int h, uint16_t c)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            FB[j * LCD_W + i] = c;
}

static int len(const char *s)
{
    int n = 0;

    while (s[n])
        n++;
    return n;
}

static void text(const char *s, int x, int y, int scale, uint16_t fg, uint16_t bg)
{
    for (; *s; s++, x += 8 * scale) {
        const unsigned char *g = font8x16[(*s >= 32 && *s < 127 ? *s : '?') - 32];

        for (int row = 0; row < 16; row++)
            for (int col = 0; col < 8; col++)
                fill(x + col * scale, y + row * scale, scale, scale,
                     g[row] >> (7 - col) & 1 ? fg : bg);
    }
}

static void centered(const char *s, int y, int scale, uint16_t fg)
{
    text(s, (LCD_W - len(s) * 8 * scale) / 2, y, scale, fg, PANEL);
}

/* "%u s" without a C library */
static void seconds(uint32_t v, char *out)
{
    char tmp[12];
    int n = 0;

    do
        tmp[n++] = '0' + v % 10;
    while (v /= 10);
    while (n)
        *out++ = tmp[--n];
    *out++ = ' ';
    *out++ = 's';
    *out = 0;
}

static void hex(uint32_t v, char *out)
{
    *out++ = '0';
    *out++ = 'x';
    for (int i = 28; i >= 0; i -= 4)
        *out++ = "0123456789ABCDEF"[v >> i & 15];
    *out = 0;
}

static void show(void)
{
    GR0(0x0c) = (uint32_t)FB;                   /* FLM2: frame buffer */
    GR0(0x10) = (LCD_W * 2) << 16;              /* FLM3: line stride */
    GR0(0x18) = (LCD_H - 1) << 16;              /* FLM5: lines - 1 */
    GR0(0x1c) = 0u << 28 | (LCD_W - 1) << 16;   /* FLM6: RGB565, width - 1 */
    GR0(0x24) = 0;
    GR0(0x28) = 0;
    GR0(0x20) = 2;                              /* AB1: show this plane */
    GR0(0x04) = 1;                              /* FLM_RD: read the buffer */
    GR0(0x00) = 0x111;                          /* update at the next vsync */
}

static void hide(void)
{
    GR0(0x04) = 0;
    GR0(0x20) = 0;
    GR0(0x00) = 0x111;
}

/* Off as the stock firmware does it. Only POWER wakes the CPU again, through
 * a reset with DSFR bit 10 set: the bootstrap, the hook, and so on. */
static void __attribute__((noreturn)) switch_off(void)
{
    led(0);
    fill(20, 20, LCD_W - 40, LCD_H - 40, PANEL);
    centered("Switching off", (LCD_H - 32) / 2, 2, WHITE);
    while (power_down())                /* let go first, or that press wakes us */
        ;
    hide();
    P11 &= ~SDPWS;                      /* SD slot power off */
    P7 &= ~PWRS;                        /* the radio's other rails off */
    /* as the stock firmware (main image 0x20078278) */
    L2_POWER_CTRL = 1;                  /* L2 cache controller: standby mode */
    (void)L2_POWER_CTRL;
    DSCTR = 0;                          /* wake up through the normal boot */
    DSSSR = DSFR_PWRK;                  /* POWER may wake us, nothing else */
    DSESR &= ~DSFR_PWRK;                /* on the press (falling edge) */
    (void)DSFR;
    DSFR = 0;                           /* flags clear: read, then write 0 */
    ICCICR = 0;                         /* GIC CPU interface off */
    STBCR1 = 0xC0;                      /* STBY | DEEP */
    (void)STBCR1;                       /* written before the WFI */
    __asm__ volatile("cpsid if");
    for (;;)
        __asm__ volatile("dsb\n\twfi");
}

int main(void)
{
    char line[48], num[12];
    uint32_t mark, blink, held_since = 0, secs = 0;
    int held = 0, lit = 1;

    pmu_start();
    PIBC8 |= PWRK;                      /* the POWER key's input buffer */
    led(1);

    fill(0, 0, LCD_W, LCD_H, BG);
    fill(20, 20, LCD_W - 40, LCD_H - 40, PANEL);
    centered("Loaded from", 40, 2, GREY);
    centered("the SD card", 76, 3, YELLOW);

    hex((uint32_t)main, num);
    {                                   /* "main() is at 0x201000xx" */
        const char *prefix = "main() is at ";
        int i = 0;

        for (; prefix[i]; i++)
            line[i] = prefix[i];
        for (int j = 0; num[j]; j++)
            line[i++] = num[j];
        line[i] = 0;
    }
    centered(line, 140, 1, WHITE);
    centered("Hold POWER 1 s to switch off", 236, 1, GREY);
    seconds(0, num);
    centered(num, 180, 2, YELLOW);
    show();

    while (power_down())                /* still held from the press that woke us */
        ;

    mark = blink = ticks();
    for (;;) {
        uint32_t now = ticks();

        if (now - mark >= TICKS_PER_SEC) {
            mark += TICKS_PER_SEC;
            seconds(++secs, num);
            fill(140, 180, 200, 32, PANEL);
            centered(num, 180, 2, YELLOW);
        }
        if (power_down()) {
            if (!held) {
                held = 1;
                held_since = now;
                led(1);                 /* steady while POWER is down */
            } else if (now - held_since >= TICKS_PER_SEC) {
                switch_off();
            }
        } else {
            held = 0;
            if (now - blink >= TICKS_PER_SEC / 2) {
                blink = now;
                led(lit = !lit);        /* on 0.5 s, off 0.5 s */
            }
        }
    }
}
