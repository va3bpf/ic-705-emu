/* Console: 60x17 characters of the 8x16 font on the LCD (VDC5 plane GR0,
 * RGB565 frame buffer at 0x20900000), and the same text on SCIF0 at
 * 115200 8N1. In the emulator SCIF0 is TCP port 4500+N with --vnc N, shown
 * in ic705_panel.py's serial log. On a real radio SCIF0's TxD pin would also
 * need its pin function set; the emulator does not model pin multiplexing. */
#include "sdboot.h"
#include "font.h"                       /* examples/power/font.h */

#define LCD_W 480
#define LCD_H 272
#define FB    ((volatile uint16_t *)0x20900000)
#define COLS  (LCD_W / 8)
#define ROWS  (LCD_H / 16)
#define BG    RGB(0, 24, 48)

#define GR0(off) REG32(0xFCFF7600u + (off))

#define SCIF0   0xE8007000
#define SCSMR   REG16(SCIF0 + 0x00)
#define SCBRR   REG8(SCIF0 + 0x04)
#define SCSCR   REG16(SCIF0 + 0x08)
#define SCFTDR  REG8(SCIF0 + 0x0C)
#define SCFSR   REG16(SCIF0 + 0x10)
#define SCFCR   REG16(SCIF0 + 0x18)
#define SCEMR   REG16(SCIF0 + 0x28)
#define STBCR4  REG8(0xFCFE0424)        /* bit 7: SCIF0 module stop */
#define STBCR9  REG8(0xFCFE0438)        /* bit 1: VDC50 module stop */
#define P7      REG16(0xFCFE301C)
#define PM7     REG16(0xFCFE331C)
#define PWRS    (1u << 15)              /* P7_15: the radio's rails, the LCD's too */
#define FSR_TDFE (1u << 5)
#define FSR_TEND (1u << 6)

static int col, row;
static uint16_t colour = C_TEXT;

static void serial_put(char c)
{
    while (!(SCFSR & FSR_TDFE))
        ;
    SCFTDR = c;
    SCFSR = (uint16_t)~(FSR_TDFE | FSR_TEND);
}

static void draw(char c, int x, int y)
{
    const unsigned char *g = font8x16[(c >= 32 && c < 127 ? c : '?') - 32];

    for (int j = 0; j < 16; j++)
        for (int i = 0; i < 8; i++)
            FB[(y * 16 + j) * LCD_W + x * 8 + i] = g[j] >> (7 - i) & 1 ? colour : BG;
}

static void scroll(void)
{
    volatile uint32_t *fb = (volatile uint32_t *)FB;
    const int line = 16 * LCD_W / 2, all = LCD_H * LCD_W / 2;

    for (int i = 0; i < all - line; i++)
        fb[i] = fb[i + line];
    for (int i = all - line; i < all; i++)
        fb[i] = (uint32_t)BG << 16 | BG;
}

static void put(char c)
{
    if (c == '\n') {
        serial_put('\r');
        serial_put('\n');
        col = 0;
        if (++row == ROWS) {
            scroll();
            row = ROWS - 1;
        }
        return;
    }
    serial_put(c);
    if (col < COLS)
        draw(c, col++, row);
}

void say_colour(uint16_t rgb565)
{
    colour = rgb565;
}

void say(const char *fmt, ...)
{
    char line[160];
    va_list ap;

    va_start(ap, fmt);
    vformat(line, sizeof line, fmt, ap);
    va_end(ap);
    for (const char *s = line; *s; s++)
        put(*s);
}

void console_init(void)
{
    STBCR4 &= ~0x80;
    STBCR9 &= ~0x02;                    /* VDC50 */
    (void)STBCR9;
    P7 |= PWRS;                         /* the LCD's supply: latch high, then drive */
    PM7 &= ~PWRS;
    SCSCR = 0;
    SCFCR = 6;                          /* reset both FIFOs */
    SCFSR = 0;
    SCSMR = 0;                          /* 8N1, P1 clock / 1 */
    SCEMR = 0;
    SCBRR = 66666667u / (32 * 115200) - 1;
    SCFCR = 0;
    SCSCR = 1u << 5;                    /* TE */

    for (int i = 0; i < LCD_W * LCD_H; i++)
        FB[i] = BG;
    GR0(0x0c) = (uint32_t)FB;                   /* FLM2: frame buffer */
    GR0(0x10) = (LCD_W * 2) << 16;              /* FLM3: line stride */
    GR0(0x18) = (LCD_H - 1) << 16;              /* FLM5: lines - 1 */
    GR0(0x1c) = 0u << 28 | (LCD_W - 1) << 16;   /* FLM6: RGB565, width - 1 */
    GR0(0x24) = 0;                              /* AB2: vertical start */
    GR0(0x28) = 0;                              /* AB3: horizontal start */
    GR0(0x20) = 2;                              /* AB1: show the plane */
    GR0(0x04) = 1;                              /* FLM_RD: read the buffer */
    GR0(0x00) = 0x111;                          /* apply at the next vsync */
}
