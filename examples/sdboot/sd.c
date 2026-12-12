/*
 * SD card on SDHI0 (0xE804E000), the IC-705's SD slot: card bring-up and
 * sector reads, polled, with the CPU moving the data through SD_BUF0 (no DMA,
 * no interrupts). Registers: RZ/A1H hardware manual chapter 50; the emulator's
 * model is qemu/machine/sdhi.c.
 *
 * SD_CMD takes the command index; ACMDs add 0x40 and need CMD55 first. In
 * this "normal mode" the controller picks the response type and the data
 * direction from the index. SD_INFO1 reports response end and access end,
 * SD_INFO2 the errors, the busy flag and BRE (a block is in the buffer).
 * For CMD18 the SEC bit in SD_STOP and SD_SECCNT make the controller stop
 * the card itself (auto CMD12) after the last block.
 *
 * What is outside the controller, sd_board_on() sets up: the slot's power
 * (P11_3), SDHI0's module clocks (STBCR12) and its pins (P11_4 to P11_11,
 * alternative mode 2), as the stock firmware leaves them. At reset all three
 * are off. The emulator models the first two (qemu/machine/sdhi.c).
 */
#include "sdboot.h"

#define SDHI0           0xE804E000u
#define SD_CMD          REG16(SDHI0 + 0x00)
#define SD_ARG0         REG16(SDHI0 + 0x04)
#define SD_ARG1         REG16(SDHI0 + 0x06)
#define SD_STOP         REG16(SDHI0 + 0x08)
#define SD_SECCNT       REG16(SDHI0 + 0x0A)
#define SD_RSP00        REG16(SDHI0 + 0x0C)
#define SD_RSP01        REG16(SDHI0 + 0x0E)
#define SD_INFO1        REG16(SDHI0 + 0x1C)
#define SD_INFO2        REG16(SDHI0 + 0x1E)
#define SD_INFO1_MASK   REG16(SDHI0 + 0x20)
#define SD_INFO2_MASK   REG16(SDHI0 + 0x22)
#define SD_CLK_CTRL     REG16(SDHI0 + 0x24)
#define SD_SIZE         REG16(SDHI0 + 0x26)
#define SD_OPTION       REG16(SDHI0 + 0x28)
#define SD_BUF0         REG32(SDHI0 + 0x30)
#define CC_EXT_MODE     REG16(SDHI0 + 0xD8)
#define SOFT_RST        REG16(SDHI0 + 0xE0)

#define INFO1_RESP_END   (1u << 0)
#define INFO1_ACCESS_END (1u << 2)
#define INFO1_CARD_IN    (1u << 5)      /* SD_CD: a card is in the slot */
#define INFO2_ERRORS     0x807Fu        /* ERR0..ERR6, illegal access */
#define INFO2_BRE        (1u << 8)
#define INFO2_BWE        (1u << 9)
#define INFO2_SCLKDIVEN  (1u << 13)     /* the clock may be changed */
#define INFO2_CBSY       (1u << 14)
#define STOP_STP         (1u << 0)
#define STOP_SEC         (1u << 8)
#define CLK_EN           (1u << 8)
/* SD_CLK = P1phi (64 MHz) / divider */
#define CLK_DIV256       0x40           /* 250 kHz: identification */
#define CLK_DIV4         0x01           /* 16 MHz: default speed (up to 25 MHz) */
#define CLK_DIV2         0x00           /* 32 MHz: high speed (up to 50 MHz) */
#define OPTION_1BIT      (1u << 15)
#define CMD6_READ        0x1C06         /* extended mode: R1, one 64-byte block in */

#define ACMD(n)          (0x40 | (n))

static int started, sdhc;
static uint32_t rca;
int sd_step;                    /* how far sd_init() got, for diagnostics */
static uint32_t polls;          /* see expired() */

/* Every wait loop also counts its polls, so it ends even if ticks() stood
 * still. A poll is a register read, well over 50 ns: the limit is seconds. */
#define POLL_LIMIT 100000000u

static void start(void)
{
    if (started)
        return;
    SOFT_RST = 0;                       /* reset the controller ... */
    SOFT_RST = 1;                       /* ... and release it */
    SD_INFO1_MASK = 0x031D;             /* no interrupts: everything is polled */
    SD_INFO2_MASK = 0x8B7F;
    CC_EXT_MODE = 0;                    /* the CPU moves the data, no DMA */
    SD_OPTION |= OPTION_1BIT;           /* one data line is enough for a loader */
    SD_SIZE = 512;
    started = 1;
}

/* Take SDHI0 over as examples/sdhook leaves it for the program it starts:
 * clocked, set up, the card detected. sd_init() then skips the controller
 * reset and its card-detect wait (SD_OPTION.CTOP, 262 ms). The bus goes back
 * to one data line until sd_init() has the card switched to four again. */
void sd_adopt(void)
{
    started = 1;
    SD_OPTION |= OPTION_1BIT;
    SD_SIZE = 512;
}

/* Leave SDHI0 as reset left it, for whatever runs next (the stock firmware's
 * own SD driver sets it up from scratch). */
void sd_stop(void)
{
    if (!started)
        return;
    SD_CLK_CTRL = 0;                    /* clock off */
    SOFT_RST = 0;                       /* controller held in reset */
    started = 0;
}

/* Port 11 (service manual MAIN UNIT 6/8): P11_3 SDPWS, high = slot power on;
 * P11_4..P11_11 SD_CD, SD_WP, D1, D0, CLK, CMD, D3, D2 */
#define P11         REG16(0xFCFE302C)
#define PM11        REG16(0xFCFE332C)
#define PMC11       REG16(0xFCFE342C)
#define PFC11       REG16(0xFCFE352C)
#define PFCE11      REG16(0xFCFE362C)
#define PFCAE11     REG16(0xFCFE3A2C)
#define PIBC11      REG16(0xFCFE702C)
#define PBDC11      REG16(0xFCFE712C)
#define PIPC11      REG16(0xFCFE722C)
#define SDPWS       (1u << 3)
#define SD_PINS     0x0FF0u             /* P11_4..P11_11 */
#define SD_BIDIR    0x0EC0u             /* D0..D3, CMD */
#define STBCR12     REG8(0xFCFE0444)
#define STBCR12_SDHI0 0x0Cu             /* MSTP123, MSTP122 */

static int expired(uint32_t t0, uint32_t ms);

void sd_board_on(void)
{
    uint32_t t0;

    if (!(P11 & SDPWS) || PM11 & SDPWS) {
        P11 |= SDPWS;                   /* latch high first, then drive */
        PM11 &= ~SDPWS;
        for (t0 = ticks(); !expired(t0, 20);)
            ;                           /* the slot's 3.3 V comes up */
    }
    STBCR12 &= ~STBCR12_SDHI0;
    (void)STBCR12;                      /* in effect before the next access */

    /* the stock firmware's order: pins to GPIO input, then the function */
    PIBC11 &= ~SD_PINS;
    PBDC11 &= ~SD_PINS;
    PM11 |= SD_PINS;
    PMC11 &= ~SD_PINS;
    PIPC11 &= ~SD_PINS;
    PBDC11 |= SD_BIDIR;
    PFC11 |= SD_PINS;                   /* mode 2: PFC 1, PFCE 0, PFCAE 0 */
    PFCE11 &= ~SD_PINS;
    PFCAE11 &= ~SD_PINS;
    PIPC11 |= SD_PINS;
    PMC11 |= SD_PINS;
}

static int expired(uint32_t t0, uint32_t ms)
{
    return ticks() - t0 > ms * TICKS_PER_MS || ++polls > POLL_LIMIT;
}

/* After the controller's reset release, the card-detect bit shows the card
 * only after SD_OPTION.CTOP's sampling time: reset value P1 x 2^24, 262 ms at
 * 64 MHz (a real IC-705 never saw the card within 50 ms). Give it 1 s. */
int sd_card_present(void)
{
    uint32_t t0;

    start();
    for (t0 = ticks(); !(SD_INFO1 & INFO1_CARD_IN);)
        if (expired(t0, 1000))
            return 0;
    return 1;
}

int sd_is_sdhc(void)
{
    return sdhc;
}

/* Wait for @bit in SD_INFO1 (@info2 = 0) or SD_INFO2, then clear it. */
static int wait(uint16_t bit, int info2, uint32_t ms)
{
    uint32_t t0 = ticks();

    for (;;) {
        uint16_t e = SD_INFO2 & INFO2_ERRORS;

        if (e) {
            SD_INFO2 = (uint16_t)~e;
            SD_INFO1 = (uint16_t)~(INFO1_RESP_END | INFO1_ACCESS_END);
            return E_CARD;
        }
        if (info2 ? SD_INFO2 & bit : SD_INFO1 & bit) {
            if (info2)
                SD_INFO2 = (uint16_t)~bit;
            else
                SD_INFO1 = (uint16_t)~bit;
            return 0;
        }
        if (expired(t0, ms))
            return E_TIMEOUT;
    }
}

static int not_busy(uint32_t ms)
{
    uint32_t t0 = ticks();

    while (SD_INFO2 & INFO2_CBSY)
        if (expired(t0, ms))
            return E_BUSY;
    return 0;
}

/* Send a command and wait for its response. Without data, also until the
 * controller is free again (the card may hold the bus busy, e.g. after CMD7);
 * with data the caller then reads the blocks. */
static int command(uint16_t cmd, uint32_t arg, int data)
{
    int r;

    if ((r = not_busy(100)))
        return r;
    SD_INFO1 = (uint16_t)~(INFO1_RESP_END | INFO1_ACCESS_END);
    SD_INFO2 = (uint16_t)~(INFO2_ERRORS | INFO2_BRE);
    SD_ARG0 = (uint16_t)arg;
    SD_ARG1 = (uint16_t)(arg >> 16);
    SD_CMD = cmd;
    if ((r = wait(INFO1_RESP_END, 0, 500)) || data)
        return r;
    r = not_busy(500);
    SD_INFO1 = (uint16_t)~INFO1_ACCESS_END;
    return r;
}

static uint32_t response(void)
{
    return SD_RSP00 | (uint32_t)SD_RSP01 << 16;
}

static int set_clock(uint16_t div)
{
    uint32_t t0 = ticks();


    while (!(SD_INFO2 & INFO2_SCLKDIVEN))
        if (expired(t0, 100))
            return E_BUSY;
    SD_CLK_CTRL = div;                  /* clock off while the divider changes */
    SD_CLK_CTRL = CLK_EN | div;
    return 0;
}

/* Read @words 32-bit words of the block now coming. */
static int read_block(uint32_t *p, int words)
{
    int r = wait(INFO2_BRE, 1, 500);

    if (!r)
        for (int i = 0; i < words; i++)
            *p++ = SD_BUF0;
    return r;
}

/* The stock firmware's bus: 4 data lines (ACMD6), then high speed (CMD6
 * function group 1 = 1) and SD_CLK 32 MHz. Each step that fails leaves the
 * one before: 1 line, or 16 MHz, which every card takes. */
static void faster(void)
{
    uint32_t status[16];
    int r;

    if (command(55, rca << 16, 0) || command(ACMD(6), 2, 0))
        return;
    SD_OPTION &= ~OPTION_1BIT;

    if (!sdhc)
        return;                         /* CMD6 is SD 1.10 on; SDSC may lack it */
    SD_SIZE = 64;                       /* the switch status: 512 bits */
    r = command(CMD6_READ, 0x80FFFFF1u, 1);
    if (!r)
        r = read_block(status, 16);
    if (!r)
        r = wait(INFO1_ACCESS_END, 0, 500);
    SD_SIZE = 512;
    if (r) {
        SD_STOP = STOP_STP;
        SD_STOP = 0;
        return;
    }
    /* bits 379:376, the function group 1 now selected: low nibble of byte 16 */
    if ((((const uint8_t *)status)[16] & 0x0F) == 1)
        set_clock(CLK_DIV2);
}

int sd_init(void)
{
    uint32_t t0, ocr = 0;
    int v2, r;

    polls = 0;
    sd_step = 1;                        /* 1 card detect */
    if (!sd_card_present())
        return E_NOCARD;
    sdhc = 0;
    sd_step = 2;                        /* 2 identification clock */
    if ((r = set_clock(CLK_DIV256)))
        return r;
    for (t0 = ticks(); !expired(t0, 2);)
        ;                               /* 74+ clocks before the first command */

    sd_step = 3;                        /* 3 CMD0 */
    if ((r = command(0, 0, 0)))         /* GO_IDLE_STATE */
        return r;
    /* SEND_IF_COND: a version 2 card echoes the pattern, an old one stays silent */
    v2 = command(8, 0x1AA, 0) == 0 && (response() & 0xFFF) == 0x1AA;

    sd_step = 4;                        /* 4 ACMD41: power-up */
    for (t0 = ticks(); !(ocr & 0x80000000u);) {  /* until power-up is done */
        if (expired(t0, 1000))
            return E_UNUSABLE;
        if ((r = command(55, 0, 0)) || (r = command(ACMD(41), v2 ? 0x40FF8000u : 0x00FF8000u, 0)))
            return r;
        ocr = response();
    }
    sdhc = v2 && (ocr & 0x40000000u);   /* CCS: block addressing */

    sd_step = 5;                        /* 5 CMD2 */
    if ((r = command(2, 0, 0)))         /* ALL_SEND_CID */
        return r;
    sd_step = 6;                        /* 6 CMD3 */
    if ((r = command(3, 0, 0)))         /* SEND_RELATIVE_ADDR */
        return r;
    rca = response() >> 16;
    sd_step = 7;                        /* 7 CMD7 */
    if ((r = command(7, rca << 16, 0))) /* SELECT_CARD: transfer state */
        return r;
    sd_step = 8;                        /* 8 CMD16 */
    if (!sdhc && (r = command(16, 512, 0)))     /* SET_BLOCKLEN */
        return r;
    sd_step = 9;                        /* 9 transfer clock */
    if ((r = set_clock(CLK_DIV4)))
        return r;
    faster();
    return 0;
}

int sd_read(uint32_t sector, uint32_t count, void *buffer)
{
    uint32_t *p = buffer;

    while (count) {
        uint32_t n = count > 128 ? 128 : count;
        int r;

        if (n == 1) {
            SD_STOP = 0;
        } else {
            SD_STOP = STOP_SEC;         /* stop the card after SD_SECCNT blocks */
            SD_SECCNT = n;
        }
        r = command(n == 1 ? 17 : 18, sdhc ? sector : sector * 512, 1);
        for (uint32_t b = 0; !r && b < n; b++, p += 128)
            r = read_block(p, 128);
        if (!r)
            r = wait(INFO1_ACCESS_END, 0, 500);
        if (r) {
            SD_STOP = STOP_STP;         /* abandon the transfer */
            SD_STOP = 0;
            return r;
        }
        sector += n;
        count -= n;
    }
    return 0;
}

/* Write the 128 words of one block when the controller asks for them. */
static int write_block(const uint32_t *p)
{
    int r = wait(INFO2_BWE, 1, 500);

    if (!r)
        for (int i = 0; i < 128; i++)
            SD_BUF0 = *p++;
    return r;
}

/* After a write: until the card has programmed the data and is back in the
 * transfer state (CMD13 SEND_STATUS: READY_FOR_DATA, CURRENT_STATE 4). */
static int card_ready(uint32_t ms)
{
    uint32_t t0 = ticks();

    for (;;) {
        int r = command(13, rca << 16, 0);
        uint32_t s = response();

        if (!r && (s & 0x100) && (s >> 9 & 0xF) == 4)
            return 0;
        if (!r && (s & 0xFDF90000u))    /* error bits of the card status */
            return E_CARD;
        if (expired(t0, ms))
            return E_TIMEOUT;
    }
}

int sd_write(uint32_t sector, uint32_t count, const void *buffer)
{
    const uint32_t *p = buffer;

    while (count) {
        uint32_t n = count > 128 ? 128 : count;
        int r;

        if (n == 1) {
            SD_STOP = 0;
        } else {
            SD_STOP = STOP_SEC;         /* auto CMD12 after SD_SECCNT blocks */
            SD_SECCNT = n;
        }
        r = command(n == 1 ? 24 : 25, sdhc ? sector : sector * 512, 1);
        for (uint32_t b = 0; !r && b < n; b++, p += 128)
            r = write_block(p);
        if (!r)
            r = wait(INFO1_ACCESS_END, 0, 2000);
        if (r) {
            SD_STOP = STOP_STP;
            SD_STOP = 0;
            card_ready(1000);
            return r;
        }
        if ((r = card_ready(1000)))
            return r;
        sector += n;
        count -= n;
    }
    return 0;
}
