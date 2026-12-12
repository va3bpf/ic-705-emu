/* The IC-705 LCD, brought up as the stock firmware does it. Traced in the
 * emulator (QEMU trace memory_region_ops_write) from a stock power-on, and
 * read in the stock main image:
 *
 *   0x20198e34  board "LCD open": R_VDC5_Initialize (0x2012821c), sync
 *               control (0x201283b4), TCON (0x2019950c), display output
 *               (0x20128484 -> 0x2012c060)
 *   0x20198d48  VDC50 module clock, bus request, then the pins (0x20199388)
 *   0x2019914c, 0x20199058  graphics plane GR2: read setup, start
 *   0x2013cf7c  "LCD close": pins back to GPIO, P6_7 low
 *
 * The panel is 480x272 RGB565, scanned 530 clocks x 287 lines, with no
 * command interface: the stock firmware sends it nothing over SPI. Its 20
 * signals are P6_8..15 (function 6), P10_8..15 and P11_12..15 (function 5).
 * P6_7 goes high with them and low when the LCD closes: LCD_ON, the panel's
 * DISP (service manual p80, J71 pin 6). P8_15 is LCD_PWS, the display
 * unit's supply switch (J71 pin 26): high while the stock firmware runs.
 *
 * The backlight belongs to the sub-CPU (TIM2 CH1 on its PA15, BKLV), set
 * through its register block over the SCIF3 link (sub_write() below). After
 * a switch-off the sub-CPU has stopped that PWM: the stock firmware first
 * sends the power-on frames in sub_power_on() (traced in the emulator
 * running Icom's sub-CPU firmware; "fb a3 a3 fe" starts TIM2).
 *
 * The sub-CPU's register block, "fc <first> <values...> fe" (its handler at
 * 0x08003a80 in the sub-CPU image; a value of 0xF0 or more goes as
 * "ff <low nibble>"):
 *
 *   0, 1    backlight: TIM2 CCR1, big-endian, out of 416
 *   2       outputs: bit 0 RX LED (PA11), 1 TX LED (PA12), 2 TEMP_PWS (PB2,
 *           the thermistor's supply), 3 BT_TEST (PH0), 4 BTHOP (PH1, the
 *           Bluetooth module's power). The stock firmware keeps it at 0x04
 *   3..10   frequency in BCD (6..10) and the duplex shift (3..5); the
 *           sub-CPU picks the band from it
 *   11..13  requests for data back (ADC readings, status), one bit each
 *   14..21  the thresholds of the front-panel key ladders: four pairs,
 *           ADC value (8 bits) from..to for keys 4, 3, 2, 1
 *
 * The automatic backlight is the stock firmware's too (main image
 * 0x20061bfc): the light sensor PHOTOL on AN0, its 10-bit reading through
 * 0 50 800 1023 -> 0 400 1150 3000, filtered (up fast, down slowly), then
 * 0..3000 -> 25..768, at most 415, on the PWM steps of its curve; a step
 * every 0.1 s. 25 and 768 are the defaults of a calibration pair the stock
 * firmware keeps in its settings. The stock firmware starts the filter from
 * its manual level; this program from the first reading. */
#include <stdint.h>
#include "lcd.h"

#define REG8(a)  (*(volatile uint8_t *)(a))
#define REG16(a) (*(volatile uint16_t *)(a))
#define REG32(a) (*(volatile uint32_t *)(a))

/* module stop and bus requests */
#define STBCR3      REG8(0xFCFE0420)        /* bit 1: cleared with the ADC's */
#define STBCR4      REG8(0xFCFE0424)        /* bit 4: SCIF3 */
#define STBCR6      REG8(0xFCFE042C)        /* bit 7: ADC */
#define STBCR9      REG8(0xFCFE0438)        /* bit 1: VDC50 */
#define STBREQ2     REG8(0xFCFE0034)        /* bit 5: VDC50 bus stop request */
#define STBACK2     REG8(0xFCFE0044)

/* GPIO, port n */
#define P(n)        REG16(0xFCFE3000 + 4 * (n))
#define PPR(n)      REG16(0xFCFE3200 + 4 * (n))
#define PM(n)       REG16(0xFCFE3300 + 4 * (n))
#define PMC(n)      REG16(0xFCFE3400 + 4 * (n))
#define PFC(n)      REG16(0xFCFE3500 + 4 * (n))
#define PFCE(n)     REG16(0xFCFE3600 + 4 * (n))
#define PFCAE(n)    REG16(0xFCFE3A00 + 4 * (n))
#define PIBC(n)     REG16(0xFCFE7000 + 4 * (n))
#define PBDC(n)     REG16(0xFCFE7100 + 4 * (n))
#define PIPC(n)     REG16(0xFCFE7200 + 4 * (n))

#define PWRS        (1u << 15)              /* P7_15: the radio's supply rails */
#define LCD_EN      (1u << 7)               /* P6_7: LCD_ON, to the panel's DISP */
#define LCD_PWS     (1u << 15)              /* P8_15: LCD_PWS, the display unit's supply */
#define SCTRG       (1u << 11)              /* P7_11: request to the sub-CPU, low = request */
#define SCACK       (1u << 9)               /* P7_9: its acknowledge, low */
#define SCSCK       (1u << 2)               /* P5_2..4: SCIF3 SCK, TxD, RxD */
#define SCTXD       (1u << 3)
#define SCRXD       (1u << 4)

/* SCIF3, clock-synchronous master of the sub-CPU's SPI1 */
#define SCIF3       0xE8008800
#define SCSMR       REG16(SCIF3 + 0x00)
#define SCBRR       REG8(SCIF3 + 0x04)
#define SCSCR       REG16(SCIF3 + 0x08)
#define SCFTDR      REG8(SCIF3 + 0x0C)
#define SCFSR       REG16(SCIF3 + 0x10)
#define SCFCR       REG16(SCIF3 + 0x18)
#define SCFDR       REG16(SCIF3 + 0x1C)     /* bits 12:8: bytes waiting to go */
#define SCSPTR      REG16(SCIF3 + 0x20)
#define SCFSR_TEND  (1u << 6)
#define SCFSR_TDFE  (1u << 5)

/* A/D converter */
#define ADDRA       REG16(0xE8005800)       /* AN0, 10 bits in 15:6 */
#define ADCSR       REG16(0xE8005860)
#define ADCSR_ADF   (1u << 15)
#define ADCSR_ADST  (1u << 13)
#define ADCSR_CKS2  (2u << 6)               /* the stock firmware's clock select */
#define PHOTOL      (1u << 8)               /* P1_8: AN0, the light sensor */

#define VDC5(off)   REG32(0xFCFF7400 + (off) - 0x7400)  /* offsets as in the trace */
#define PANEL_CLK   REG16(0xFCFF7A98)

extern uint32_t lcd_ticks(void);           /* app.c: the cycle counter */
#define TICKS_PER_MS 6000u

static void wait_ms(uint32_t ms)
{
    uint32_t t0 = lcd_ticks();

    for (uint32_t n = 0; lcd_ticks() - t0 < ms * TICKS_PER_MS && n < ms * 100000u; n++)
        __asm__ volatile("" ::: "memory");
}

/* Pins @mask of @port to alternative function @mode (1..8), in the stock
 * firmware's order: input buffer and bidirection off, the function, then
 * PIPC and PMC. */
static void pins_function(int port, uint16_t mask, int mode)
{
    int m = mode - 1;

    PIBC(port) &= ~mask;
    PBDC(port) &= ~mask;
    PFC(port) = m & 1 ? PFC(port) | mask : PFC(port) & ~mask;
    PFCE(port) = m & 2 ? PFCE(port) | mask : PFCE(port) & ~mask;
    PFCAE(port) = m & 4 ? PFCAE(port) | mask : PFCAE(port) & ~mask;
    PIPC(port) |= mask;
    PMC(port) |= mask;
}

static void pins_gpio(int port, uint16_t mask)
{
    PMC(port) &= ~mask;
    PIPC(port) &= ~mask;
}

static void output(int port, uint16_t mask, int high)
{
    P(port) = high ? P(port) | mask : P(port) & ~mask;
    PM(port) &= ~mask;
}

/* ---- the sub-CPU link ---- */

static int link_ready;

static void link_init(void)
{
    if (link_ready)
        return;
    STBCR4 &= ~0x10;                        /* SCIF3 clock on */
    (void)STBCR4;
    SCSCR = 0;
    SCSPTR = 3;
    SCFCR = 6;                              /* both FIFOs reset */
    SCFSR = 0;
    SCSMR = 0x80;                           /* clock synchronous */
    SCBRR = 7;
    SCFCR = 0x30;
    pins_function(5, SCSCK | SCRXD, 5);     /* SCK and RxD stay SCIF3 */
    output(5, SCTXD, 1);                    /* TxD a GPIO between frames, high */
    PIBC(7) |= SCACK;
    output(7, SCTRG, 1);
    wait_ms(10);                            /* the sub-CPU sees the line idle first */
    link_ready = 1;
}

/* Frames sent, and how many the sub-CPU acknowledged (SCACK low on the
 * request, high again on the release) with every byte sent. */
static struct lcd_link_stats stats;

const struct lcd_link_stats *lcd_link_stats(void)
{
    return &stats;
}

static int wait_scack(int level)
{
    for (uint32_t t0 = lcd_ticks(); !!(PPR(7) & SCACK) != level;)
        if (lcd_ticks() - t0 > 50 * TICKS_PER_MS)
            return 0;
    return 1;
}

/* One frame to the sub-CPU, as the stock firmware sends one: request,
 * wait for the acknowledge, clock the bytes out, release.
 *
 * TEND reads 1 from reset and stays 1 until software writes 0 to it, so it
 * is cleared before the bytes go in; done is then the FIFO empty and TEND
 * set again by the last bit. Without that the wait ends at once and TE goes
 * off before anything is sent. */
static void sub_frame(const uint8_t *b, int n)
{
    int ok = 1;

    link_init();
    stats.sent++;
    P(7) &= ~SCTRG;
    ok &= wait_scack(0);
    pins_function(5, SCTXD, 5);
    SCFSR = SCFSR & ~(SCFSR_TEND | SCFSR_TDFE);
    {
        uint32_t t0 = lcd_ticks();
        int i = 0;

        for (; i < n && i < 16; i++)        /* the FIFO holds 16 */
            SCFTDR = b[i];
        SCSCR = 0x20;                       /* TE */
        while (i < n && lcd_ticks() - t0 < 10 * TICKS_PER_MS)
            if ((SCFDR >> 8 & 0x1F) < 16)
                SCFTDR = b[i++];
        while ((SCFDR >> 8 & 0x1F) && lcd_ticks() - t0 < 10 * TICKS_PER_MS)
            ;
        while (!(SCFSR & SCFSR_TEND) && lcd_ticks() - t0 < 10 * TICKS_PER_MS)
            ;
        ok &= lcd_ticks() - t0 < 10 * TICKS_PER_MS;
    }
    wait_ms(1);                             /* the last byte's bits, with room */
    SCSCR = 0;
    output(5, SCTXD, 1);
    pins_gpio(5, SCTXD);
    P(7) |= SCTRG;
    ok &= wait_scack(1);
    stats.acked += ok;
    wait_ms(2);                             /* it handles the frame and re-arms */
}

/* Registers @first.. of the sub-CPU's block (see the top of this file). */
static void sub_write(unsigned first, const uint8_t *v, int n)
{
    uint8_t f[2 + 2 * 22 + 1];
    int len = 0;

    f[len++] = 0xFC;
    f[len++] = first;
    for (int i = 0; i < n; i++) {
        if (v[i] >= 0xF0) {                 /* not to be taken for fb..fe */
            f[len++] = 0xFF;
            f[len++] = v[i] & 0x0F;
        } else {
            f[len++] = v[i];
        }
    }
    f[len++] = 0xFE;
    sub_frame(f, len);
}

static void sub_command(uint8_t c)
{
    const uint8_t f[] = { 0xFB, c, c, 0xFE };

    sub_frame(f, sizeof f);
}

/* What the stock firmware sends the sub-CPU at power-on, in its order, before
 * the first backlight level. */
static void sub_power_on(void)
{
    /* registers 0..21: backlight and outputs off, no frequency, requests for
     * every reading, the key-ladder thresholds */
    static const uint8_t block[22] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0x0C, 0x3F, 0x03,
        0xE6, 0xCC, 0xB9, 0x8D, 0x74, 0x48, 0x35, 0x19,
    };
    static const uint8_t temp_pws = 0x04, readings = 0x3F;

    sub_command(0xA4);
    sub_write(2, &temp_pws, 1);
    sub_write(12, &readings, 1);
    sub_command(0xA3);                      /* backlight PWM (TIM2) on */
    sub_command(0xA1);
    sub_write(2, &temp_pws, 1);
    sub_write(0, block, sizeof block);
}

static unsigned backlight = ~0u;

void lcd_backlight(unsigned level)
{
    uint8_t v[3];

    if (level > 416)
        level = 416;
    v[0] = level >> 8;                      /* registers 0, 1: TIM2 CCR1 */
    v[1] = level;
    v[2] = 0x04;                            /* register 2: TEMP_PWS on, LEDs off */
    sub_write(0, v, 3);
    backlight = level;
}

unsigned lcd_backlight_level(void)
{
    return backlight;
}

/* ---- automatic backlight, as the stock firmware ---- */

static void adc_init(void)
{
    static int ready;

    if (ready)
        return;
    STBCR3 &= ~0x02;                        /* as the stock firmware */
    STBCR6 &= ~0x80;                        /* ADC clock on */
    (void)STBCR6;
    wait_ms(1);
    PIPC(1) &= ~PHOTOL;                     /* P1_8 analog: function 1, PMC */
    PFC(1) &= ~PHOTOL;
    PFCE(1) &= ~PHOTOL;
    PFCAE(1) &= ~PHOTOL;
    PMC(1) |= PHOTOL;
    ADCSR = 0;
    ready = 1;
}

/* PHOTOL, 0..1023: more light, higher */
unsigned lcd_light(void)
{
    unsigned v;

    adc_init();
    ADCSR = ADCSR_ADST | ADCSR_CKS2;        /* single conversion of AN0 */
    for (uint32_t t0 = lcd_ticks(); !(ADCSR & ADCSR_ADF);)
        if (lcd_ticks() - t0 > TICKS_PER_MS)
            break;
    v = ADDRA >> 6;
    ADCSR = 0;                              /* ADF off */
    return v;
}

/* y at @x on the line through the points (xs[i], ys[i]) */
static unsigned interpolate(unsigned x, const uint16_t *xs, const uint16_t *ys, int n)
{
    if (x <= xs[0])
        return ys[0];
    for (int i = 1; i < n; i++)
        if (x <= xs[i])
            return ys[i - 1] + (x - xs[i - 1]) * (ys[i] - ys[i - 1]) / (xs[i] - xs[i - 1]);
    return ys[n - 1];
}

/* The stock firmware's backlight curve has 256 steps: 1..128, then every
 * second value to 316, then every third to 415. A level goes up to the next
 * step. */
static unsigned curve_step(unsigned p)
{
    if (p <= 128)
        return p ? p : 1;
    if (p <= 316)
        return (p + 1) & ~1u;
    return 316 + (p - 316 + 2) / 3 * 3;
}

static unsigned ambient;                    /* 0..3000, filtered */

void lcd_auto_backlight(int first)
{
    static const uint16_t sensor[] = { 0, 50, 800, 1023 };
    static const uint16_t light[] = { 0, 400, 1150, 3000 };
    static const uint16_t span[] = { 0, 3000 }, pwm[] = { 25, 768 };
    unsigned now = interpolate(lcd_light(), sensor, light, 4), level;

    if (first) {
        ambient = now;
    } else if (now > ambient) {             /* brighter: k = 97/1024, rounded up */
        ambient = ((((now << 6) * 97 + (ambient << 6) * (1024 - 97)) >> 10) + 63) >> 6;
    } else {                                /* darker: k = 10/1024 */
        ambient = (((now << 6) * 10 + (ambient << 6) * (1024 - 10)) >> 10) >> 6;
    }
    level = interpolate(ambient, span, pwm, 2);
    level = curve_step(level > 415 ? 415 : level);
    if (level != backlight)
        lcd_backlight(level);
}

/* ---- VDC5 ---- */

void lcd_on(const void *fb)
{
    output(7, PWRS, 1);                     /* the radio's rails */
    output(8, LCD_PWS, 1);                  /* the display unit's own supply */
    wait_ms(50);

    STBCR9 &= ~0x02;                        /* VDC50 clock on */
    (void)STBCR9;
    STBREQ2 &= ~0x20;                       /* and its bus */
    for (uint32_t t0 = lcd_ticks(); STBACK2 & 0x20;)
        if (lcd_ticks() - t0 > 10 * TICKS_PER_MS)
            break;

    pins_function(6, 0xFF00, 6);
    pins_function(10, 0xFF00, 5);
    pins_function(11, 0xF000, 5);
    output(6, LCD_EN, 1);

    /* system: panel clock (ICKSEL 3, divider 7), interrupts off */
    PANEL_CLK = 0;
    VDC5(0x7404) = 0;
    PANEL_CLK = 0x3007;
    PANEL_CLK = 0x3107;
    VDC5(0x7A8C) = 0;
    VDC5(0x7A90) = 0;
    VDC5(0x7A94) = 0;

    /* sync: 530 x 287 total, 480 x 272 active from (35, 12); SC0, SC1, OIR */
    static const uint32_t sc[2] = { 0x7500, 0x7C00 };
    for (int i = 0; i < 2; i++) {
        VDC5(sc[i] + 0x04) = 0;
        VDC5(sc[i] + 0x08) = 0xFFFF0000;
        VDC5(sc[i] + 0x0C) = i ? 0x101 : 0x1;
        VDC5(sc[i] + 0x10) = 0x011F0212;
        VDC5(sc[i] + 0x14) = 0;
        VDC5(sc[i] + 0x18) = 0x000C0110;
        VDC5(sc[i] + 0x1C) = 0x002301E0;
        VDC5(sc[i] + 0x00) = 0x110;
    }
    VDC5(0x7E84) = 0;
    VDC5(0x7E88) = 0;
    VDC5(0x7E8C) = 0;
    VDC5(0x7E90) = 0x212;
    VDC5(0x7E94) = 1;
    VDC5(0x7E98) = 0x000C0110;
    VDC5(0x7E9C) = 0x002301E0;
    VDC5(0x7E80) = 0x110;

    /* TCON: STVA (vertical sync), STH (horizontal sync), DE; output RGB565 */
    VDC5(0x7984) = 0x01090000;
    VDC5(0x7988) = 0x14;
    VDC5(0x798C) = 0x10;
    VDC5(0x7990) = 0x00180220;
    VDC5(0x7994) = 0x2;
    VDC5(0x7998) = 0x2;
    VDC5(0x799C) = 0x17;
    VDC5(0x79A0) = 0x002301E0;
    VDC5(0x79A4) = 0;
    VDC5(0x79C0) = 0;
    VDC5(0x7A24) = 0;
    VDC5(0x7A04) = 0x2000;
    VDC5(0x7A14) = 0x20000;

    /* every plane off but GR1's default, as the stock driver leaves them */
    VDC5(0x774C) = 0;
    VDC5(0x7700) = 0x10;
    VDC5(0x77CC) = 0;
    VDC5(0x7780) = 0x10;
    VDC5(0x77A0) = 1;
    VDC5(0x77D0) = 0;
    VDC5(0x7E4C) = 0;
    VDC5(0x7E00) = 0x110;
    VDC5(0x7FCC) = 0;
    VDC5(0x7F80) = 0x10;
    VDC5(0x7FA0) = 0;
    VDC5(0x7EEC) = 0;
    VDC5(0x7E80) = 0x110;
    VDC5(0x7620) = 0;
    VDC5(0x7600) = 0x10;
    VDC5(0x7D20) = 0x10000001;
    VDC5(0x7D00) = 0x110;
    VDC5(0x7E20) = 5;
    VDC5(0x7E34) = 0;
    VDC5(0x7E38) = 0x00FF0000;
    VDC5(0x7980) = 1;                       /* TCON update */
    VDC5(0x7A00) = 1;                       /* output update */

    /* GR2, the plane the stock UI uses: 480 x 272 RGB565 from @fb */
    VDC5(0x7708) = 0x100;
    VDC5(0x770C) = (uint32_t)fb;
    VDC5(0x7710) = 0x03C00000;              /* 960 bytes a line */
    VDC5(0x7718) = 0x010F07FF;              /* 272 lines */
    VDC5(0x771C) = 0x01DF1800;              /* 480 pixels, RGB565 */
    VDC5(0x7724) = 0x000C0110;
    VDC5(0x7728) = 0x002301E0;
    VDC5(0x772C) = 0x000C0110;
    VDC5(0x7730) = 0x002301E0;
    VDC5(0x7734) = 0;
    VDC5(0x7738) = 0x00FF0000;
    VDC5(0x7720) = 2;                       /* this plane only (stock: 3, blend) */
    VDC5(0x7704) = 1;                       /* read the frame buffer */

    /* start: sync generators, then every plane's update */
    VDC5(0x7580) = 0x100011;
    VDC5(0x7C80) = 0x100011;
    VDC5(0x7F00) = 0x11;
    VDC5(0x7600) = 0x11;
    VDC5(0x7D00) = 0x111;
    VDC5(0x7700) = 0x111;
    VDC5(0x7780) = 0x11;
    VDC5(0x7F80) = 0x11;

    sub_power_on();
    wait_ms(200);                           /* about 11 frames, as the stock firmware */
    lcd_auto_backlight(1);
}

/* As the stock "LCD close": backlight off, plane off, pins back to GPIO,
 * panel enable low. PWRS stays as it is. */
void lcd_off(void)
{
    static const uint8_t off[3] = { 0, 0, 0 };  /* backlight 0, outputs off */

    sub_write(0, off, 3);
    sub_command(0xA3);                      /* as the stock firmware at power off */
    backlight = 0;
    VDC5(0x7704) = 0;
    VDC5(0x7720) = 0;
    VDC5(0x7700) = 0x111;
    wait_ms(20);
    pins_gpio(6, 0xFF00);
    pins_gpio(10, 0xFF00);
    pins_gpio(11, 0xF000);
    output(6, LCD_EN, 0);
    output(8, LCD_PWS, 0);
}
