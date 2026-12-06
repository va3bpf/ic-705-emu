/*
 * IC-705 SPI NOR flash chips on the main CPU's RSPI channels (spi_flash.c):
 *
 *   RSPI4  DSP/FPGA configuration flash, ISSI IS25LP016D, 16 Mbit (2 MiB),
 *          RDID 9D 60 15. It holds the DSP group image of the firmware package
 *          (RZA1H_RSPI4_FLASH); the firmware streams the main DSP's program from
 *          it at boot and its updater can rewrite it.
 *   RSPI2  the Wi-Fi module's serial flash, Macronix, 32 Mbit (4 MiB), RDID
 *          C2 28 16, which the main CPU reads while it holds the Wi-Fi processor
 *          in reset (WI_NRESET low). Contents from RZA1H_RSPI2_FLASH, else erased.
 *
 * Part numbers and IDs are as read from a real IC-705 by Curium-3391's
 * ic705-backup-firmware (HARDWARE_VERIFICATION_STATUS.md); the DSP image of
 * the package is exactly 2 MiB.
 *
 * A command is the bytes between a select and a deselect (SPE 1 -> 0):
 *   06 WREN, 04 WRDI          write enable latch on / off
 *   05 RDSR                   status: WEL (bit 1); never busy
 *   9F RDID                   the chip's three ID bytes
 *   66 RSTEN, 99 RST          software reset: clears WEL
 *   03 READ, 0B FAST READ     3 address bytes (+1 dummy for 0B), then data
 *   02 PAGE PROGRAM           3 address bytes, then data ANDed into the
 *                             256-byte page, wrapping inside it
 *   20, D8 SECTOR/BLOCK ERASE 4 KiB / 64 KiB to 0xFF
 *   C7, 60 CHIP ERASE         at deselect
 * Program and erase need WEL and clear it. Changes stay in memory.
 */
#include "qemu/osdep.h"
#include "hw/arm/rza1h_debug.h"
#include "ic705.h"

#define FLASH_PAGE  256

typedef struct SpiFlash {
    const char *name;
    uint32_t size;              /* a power of two */
    uint8_t id[3];
    uint8_t *data;
    uint8_t cmd;
    int pos;                    /* bytes of the current command so far */
    uint32_t addr;
    bool wel;
    bool reset_enabled;         /* 66 seen, 99 completes the reset */
} SpiFlash;

static SpiFlash dsp_flash = { "dsp-flash", 0x200000, { 0x9D, 0x60, 0x15 } };
static SpiFlash wlan_flash = { "wlan-flash", 0x400000, { 0xC2, 0x28, 0x16 } };

static void erase(SpiFlash *f, uint32_t addr, uint32_t size)
{
    addr = (addr & (f->size - 1)) & ~(size - 1);
    memset(f->data + addr, 0xFF, size);
    rza1h_debug("flash", "%s erase %06x, %u KiB", f->name, addr, size / 1024);
}

static uint8_t flash_transfer(void *opaque, uint8_t mosi, bool frame_start)
{
    SpiFlash *f = opaque;
    int pos = f->pos++;

    if (pos == 0) {
        f->cmd = mosi;
        f->addr = 0;
        if (mosi == 0x06) {
            f->wel = true;
        } else if (mosi == 0x04) {
            f->wel = false;
        }
        return 0xFF;
    }
    switch (f->cmd) {
    case 0x05:
        return f->wel ? 0x02 : 0x00;
    case 0x9F:
        return pos <= 3 ? f->id[pos - 1] : 0xFF;
    case 0x03: case 0x0B: case 0x02: case 0x20: case 0xD8:
        if (pos <= 3) {                         /* address, MSB first */
            f->addr = f->addr << 8 | mosi;
            if (pos == 3 && (f->cmd == 0x20 || f->cmd == 0xD8) && f->wel) {
                erase(f, f->addr, f->cmd == 0x20 ? 0x1000 : 0x10000);
                f->wel = false;
            }
            return 0xFF;
        }
        if (f->cmd == 0x03 || (f->cmd == 0x0B && pos > 4)) {
            return f->data[f->addr++ & (f->size - 1)];
        }
        if (f->cmd == 0x02 && f->wel) {
            uint32_t a = (f->addr & ~(uint32_t)(FLASH_PAGE - 1)) |
                         ((f->addr + pos - 4) & (FLASH_PAGE - 1));
            f->data[a & (f->size - 1)] &= mosi;
        }
        return 0xFF;
    default:
        return 0xFF;
    }
}

static void flash_deselect(void *opaque)
{
    SpiFlash *f = opaque;

    if (f->pos) {
        rza1h_debug("flash", "%s command %02x, address %06x, %d bytes",
                    f->name, f->cmd, f->addr, f->pos);
        if (f->cmd == 0x02) {
            f->wel = false;
        } else if ((f->cmd == 0xC7 || f->cmd == 0x60) && f->wel) {
            memset(f->data, 0xFF, f->size);
            f->wel = false;
        } else if (f->cmd == 0x99 && f->reset_enabled) {
            f->wel = false;
        }
        f->reset_enabled = f->cmd == 0x66;
    }
    f->pos = 0;
}

static void attach(SpiFlash *f, int channel, const char *file)
{
    IC705SpiSlave slave = {
        .transfer = flash_transfer,
        .deselect = flash_deselect,
        .opaque = f,
    };
    gchar *contents = NULL;
    gsize size = 0;

    f->data = g_malloc(f->size);
    memset(f->data, 0xFF, f->size);
    if (file && g_file_get_contents(file, &contents, &size, NULL)) {
        memcpy(f->data, contents, MIN(size, f->size));
        g_free(contents);
    }
    rza1h_debug("flash", "%s on RSPI%d: %s, %zu bytes", f->name, channel,
                file ? file : "erased", (size_t)size);
    rza1h_rspi_attach(channel, &slave);
}

void ic705_spi_flash_attach(int channel, const char *file)
{
    if (file) {
        attach(&dsp_flash, channel, file);
    }
}

void ic705_wlan_flash_attach(int channel, const char *file)
{
    attach(&wlan_flash, channel, file);
}

const uint8_t *ic705_spi_flash_data(void)
{
    return dsp_flash.data;
}
