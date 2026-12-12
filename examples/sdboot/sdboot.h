/* SD-card program loader for the IC-705 main CPU (RZ/A1H): shared declarations. */
#ifndef SDBOOT_H
#define SDBOOT_H

#include <stdarg.h>
#include <stdint.h>

#define REG8(a)  (*(volatile uint8_t *)(a))
#define REG16(a) (*(volatile uint16_t *)(a))
#define REG32(a) (*(volatile uint32_t *)(a))

/* Memory map (10 MB on-chip RAM at 0x20000000, no external RAM):
 *   0x20000000  loader .data/.bss
 *   0x20100000  the program from the card, up to 7 MB (APP_BASE .. APP_END)
 *   0x20900000  the loader's console frame buffer
 *   0x20A00000  top of the loader's stack */
#define APP_BASE 0x20100000u
#define APP_END  0x20800000u

#ifdef SDBOOT_PMU_TICKS
/* The CPU's own cycle counter, counting every 64 cycles (PMCR.D), which the
 * caller has started: no peripheral and no module clock involved (sdhook).
 * 384 MHz CPU clock (48 MHz USB_X1, clock mode 1). QEMU counts at 1 GHz, so
 * there every time is 2.6 times shorter. */
static inline uint32_t ticks(void)
{
    uint32_t v;

    __asm__ volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(v));
    return v;
}
#define TICKS_PER_MS 6000u
#else
/* OSTM0, free running at 32 MHz (P0 clock) */
#define OSTM0_CNT REG32(0xFCFEC004)
#define TICKS_PER_MS 32000u

static inline uint32_t ticks(void)
{
    return OSTM0_CNT;
}
#endif

/* lib.c */
void *memset(void *d, int c, unsigned n);
void *memcpy(void *d, const void *s, unsigned n);
int vformat(char *out, int size, const char *fmt, va_list ap);

/* console.c: text on the LCD and SCIF0 (115200 8N1) at once */
void console_init(void);
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say_colour(uint16_t rgb565);

#define RGB(r, g, b) (uint16_t)(((r) >> 3) << 11 | ((g) >> 2) << 5 | (b) >> 3)
#define C_TEXT  RGB(220, 220, 220)
#define C_OK    RGB(120, 220, 120)
#define C_HEAD  RGB(255, 220, 0)
#define C_ERROR RGB(255, 90, 90)

/* Errors: functions return 0 or one of these. */
enum {
    E_NOCARD = -1, E_TIMEOUT = -2, E_CARD = -3, E_BUSY = -4, E_UNUSABLE = -5,
    E_NOFS = -6, E_FAT12 = -7, E_NOFILE = -8, E_TOOBIG = -9, E_CHAIN = -10, E_EMPTY = -11,
    E_FULL = -12, E_DIRFULL = -13, E_VERIFY = -14,
};

/* sd.c: SD/SDHC card on SDHI0, polled PIO */
void sd_board_on(void);                 /* slot power, module clock, pins */
int sd_card_present(void);
int sd_init(void);
int sd_read(uint32_t sector, uint32_t count, void *buffer);   /* buffer 4-byte aligned */
int sd_write(uint32_t sector, uint32_t count, const void *buffer);
int sd_is_sdhc(void);
void sd_adopt(void);                    /* SDHI0 as examples/sdhook left it */
void sd_stop(void);                     /* the controller back into reset */

/* fat.c: read-only FAT16/FAT32, root directory only */
int fat_mount(void);
int fat_find(const char *name, uint32_t *cluster, uint32_t *size);   /* "BOOT.BIN" */
/* @name in the directory starting at @dir (0: the root); a directory if @want_dir */
int fat_find_in(uint32_t dir, const char *name, int want_dir, uint32_t *cluster, uint32_t *size);
int fat_load(uint32_t cluster, uint32_t size, uint8_t *dest, uint32_t room);
void fat_list(void);                    /* print the root directory's files */
const char *fat_type(void);
#ifdef FAT_WRITE
/* Replace or create file @name in directory @dir (0: the root); @date and
 * @time in the FAT format. @data 4-byte aligned. */
int fat_write(uint32_t dir, const char *name, const uint8_t *data, uint32_t size,
              uint16_t date, uint16_t time);
int fat_dir(uint32_t dir, void (*fn)(const char *name, uint32_t size, int is_dir, void *ctx),
            void *ctx);
#endif

#endif
