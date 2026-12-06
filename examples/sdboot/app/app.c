/* Example program for the SD loader: copy app.bin to the card as BOOT.BIN.
 * It runs from RAM at 0x20100000, draws its own screen into a frame buffer
 * at 0x20800000 and counts the seconds since it started. */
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

#define OSTM0_CNT REG32(0xFCFEC004)
#define TICKS_PER_SEC 32000000u         /* the loader left OSTM0 running */

#define SCIF0_SCFTDR REG8(0xE8007000 + 0x0C)
#define SCIF0_SCFSR  REG16(0xE8007000 + 0x10)

#define BG     RGB(40, 16, 56)
#define PANEL  RGB(72, 32, 104)
#define YELLOW RGB(255, 220, 0)
#define WHITE  RGB(230, 230, 230)
#define GREY   RGB(190, 170, 210)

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

static void serial(const char *s)
{
    for (; *s; s++) {
        while (!(SCIF0_SCFSR & (1u << 5)))
            ;
        SCIF0_SCFTDR = *s;
        SCIF0_SCFSR = (uint16_t)~((1u << 5) | (1u << 6));
    }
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

int main(void)
{
    char line[48], num[12];
    uint32_t start = OSTM0_CNT, shown = 0xFFFFFFFFu;

    serial("BOOT.BIN: hello from the SD card\r\n");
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
    centered(line, 150, 1, WHITE);

    GR0(0x0c) = (uint32_t)FB;                   /* show this frame buffer */
    GR0(0x10) = (LCD_W * 2) << 16;
    GR0(0x18) = (LCD_H - 1) << 16;
    GR0(0x1c) = 0u << 28 | (LCD_W - 1) << 16;
    GR0(0x24) = 0;
    GR0(0x28) = 0;
    GR0(0x20) = 2;
    GR0(0x04) = 1;
    GR0(0x00) = 0x111;

    for (;;) {
        uint32_t s = (OSTM0_CNT - start) / TICKS_PER_SEC;

        if (s != shown) {
            shown = s;
            seconds(s, num);
            fill(140, 190, 200, 32, PANEL);
            centered(num, 190, 2, YELLOW);
        }
    }
}
