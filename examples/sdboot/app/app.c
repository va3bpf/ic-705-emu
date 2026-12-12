/* Example program for the card: copy app.bin to \IC-705\BOOT.BIN.
 *
 * It runs from RAM at 0x20100000 and uses only what works whoever started it
 * (examples/sdhook on a real radio, or the sdboot loader):
 *
 *   - timing: the CPU's own cycle counter. Peripheral timers such as OSTM0
 *     have their module clocks stopped after reset, and nothing here starts
 *     them;
 *   - the LCD, set up as the stock firmware does it (lcd.c): supply rails,
 *     VDC5, pins, backlight through the sub-CPU, its level from the light
 *     sensor as the stock automatic backlight. It shows the program's
 *     uptime;
 *   - the POWER LED (PWRDS, P10_3) stays on while it runs, as with the stock
 *     firmware (a blinking LED there means sleep);
 *   - POWER held for 1 s switches off as the stock firmware does: LCD closed,
 *     LED off, PWRS low, the CPU into deep standby with only POWER to wake
 *     it. The next press starts the radio again through the hook: a short
 *     press runs this program again, holding POWER starts the stock firmware.
 *
 * There is no serial output: SCIF0's clock is off, and waiting for it would
 * hang. */
#include <stdint.h>
#include "font.h"                       /* examples/power/font.h */
#include "lcd.h"

#define REG8(a)  (*(volatile uint8_t *)(a))
#define REG16(a) (*(volatile uint16_t *)(a))
#define REG32(a) (*(volatile uint32_t *)(a))

#define LCD_W 480
#define LCD_H 272
#define FB ((volatile uint16_t *)0x20800000)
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

#define BG     RGB(16, 20, 28)
#define WHITE  RGB(235, 235, 235)
#define GREY   RGB(150, 160, 175)
#define ACCENT RGB(255, 200, 60)

static void pmu_start(void)
{
    uint32_t pmcr;

    __asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(pmcr));
    pmcr |= 1u << 0 | 1u << 3;          /* E: enable, D: count every 64 cycles */
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 0" :: "r"(pmcr));
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 1" :: "r"(1u << 31));    /* PMCNTENSET: cycle counter */
    __asm__ volatile("isb");
}

uint32_t lcd_ticks(void)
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

static void text(const char *s, int x, int y, int scale, uint16_t fg)
{
    for (; *s; s++, x += 8 * scale) {
        const unsigned char *g = font8x16[(*s >= 32 && *s < 127 ? *s : '?') - 32];

        for (int row = 0; row < 16; row++)
            for (int col = 0; col < 8; col++)
                fill(x + col * scale, y + row * scale, scale, scale,
                     g[row] >> (7 - col) & 1 ? fg : BG);
    }
}

/* "Uptime:  hh:mm:ss" */
static void uptime(uint32_t secs)
{
    char s[] = "Uptime:  00:00:00";
    uint32_t h = secs / 3600 % 100, m = secs / 60 % 60, sec = secs % 60;

    s[9] = '0' + h / 10;
    s[10] = '0' + h % 10;
    s[12] = '0' + m / 10;
    s[13] = '0' + m % 10;
    s[15] = '0' + sec / 10;
    s[16] = '0' + sec % 10;
    text(s, 32, 140, 2, ACCENT);
}

static void screen(void)
{
    fill(0, 0, LCD_W, LCD_H, BG);
    text("IC-705  SD-card program", 32, 30, 2, WHITE);
    fill(32, 70, LCD_W - 64, 2, GREY);
    text("Running from \\IC-705\\BOOT.BIN", 32, 96, 1, GREY);
    uptime(0);
    text("POWER: hold 1 s to switch off", 32, 220, 1, GREY);
}

/* Off as the stock firmware does it. Only POWER wakes the CPU again, through
 * a reset with DSFR bit 10 set: the bootstrap, the hook, and so on. */
static void __attribute__((noreturn)) switch_off(void)
{
    led(0);
    fill(0, 0, LCD_W, LCD_H, BG);
    text("Switching off", (LCD_W - 13 * 16) / 2, (LCD_H - 32) / 2, 2, WHITE);
    while (power_down())                /* let go first, or that press wakes us */
        ;
    lcd_off();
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
    uint32_t mark, held_since = 0, secs = 0, tenths = 0;
    int held = 0;

    pmu_start();
    PIBC8 |= PWRK;                      /* the POWER key's input buffer */
    led(1);                             /* on, steady, until switch-off */

    screen();
    lcd_on((const void *)FB);
    {
        /* "Sub-CPU link: 7/7 frames acknowledged": readable with a torch if
         * the backlight stays off */
        const struct lcd_link_stats *st = lcd_link_stats();
        char s[] = "Sub-CPU link: 00/00 frames acknowledged";

        s[14] = '0' + st->acked / 10 % 10;
        s[15] = '0' + st->acked % 10;
        s[17] = '0' + st->sent / 10 % 10;
        s[18] = '0' + st->sent % 10;
        text(s, 32, 190, 1, GREY);
    }

    while (power_down())                /* still held from the press that woke us */
        ;

    mark = lcd_ticks();
    for (;;) {
        uint32_t now = lcd_ticks();

        if (now - mark >= TICKS_PER_SEC / 10) {
            mark += TICKS_PER_SEC / 10;
            lcd_auto_backlight(0);          /* every 0.1 s, as the stock firmware */
            if (++tenths % 10 == 0)
                uptime(++secs);
        }
        if (power_down()) {
            if (!held) {
                held = 1;
                held_since = now;
            } else if (now - held_since >= TICKS_PER_SEC) {
                switch_off();
            }
        } else {
            held = 0;
        }
    }
}
