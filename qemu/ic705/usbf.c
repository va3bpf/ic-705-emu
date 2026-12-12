/*
 * RZ/A1H USB0 as a USB function, and a USB host behind the IC-705's USB
 * socket (usbf.c).
 *
 * The IC-705's USB socket [SM p87, MAIN UNIT 8/8]:
 *
 *   socket - MAX14656 - TUSB2046 hub upstream port
 *                         port 2: USB0 of the main CPU (USB_0P/0M, VBUS0)
 *                         port 4: PCM2901 audio codec
 *
 * The hub and the codec run from USB3R3V, which UPWS (P7_13, output high)
 * switches on from H3R3V through Q1191/Q1192. The hub is a USB 1.1 hub, so
 * USB0 always attaches at full speed (12 Mbit/s). USB0's VBUS0 pin sees power
 * only once the host has set the hub up and switched on port 2 (PWRON2 ->
 * Q1221). P3_9 (VBUS) is the socket's own VBUS: low with a cable in. The
 * stock firmware leaves UPWS low until P3_9 goes low [FW].
 *
 * The cable is in from the start when the chardev "usbcdc" exists
 * (`-chardev socket,id=usbcdc,...`) and RZA1H_USB_CABLE is not 0, or with
 * RZA1H_USB_CABLE=1; QOM /machine/usbf "cable" plugs and unplugs it later
 * (ic705_emu.py --usb PORT). With the cable in and UPWS high, VBUS0 rises
 * 300 ms later. Once the program enables USB0 (SYSCFG.USBE) and the D+
 * pull-up (SYSCFG.DPRPU), the host resets the bus and enumerates the device
 * as Linux does: device descriptor, SET_ADDRESS, configuration, strings,
 * SET_CONFIGURATION. If the configuration has a CDC-ACM function, the host
 * sends SET_LINE_CODING and SET_CONTROL_LINE_STATE to the first one, then
 * moves bytes between its bulk endpoints and the chardev. The stock
 * firmware enumerates this way too: 0C26:0036, "Icom Inc." "IC-705", two
 * CDC-ACM functions [FW]. RZA1H_DEBUG=usb logs each step.
 *
 * Registers modelled (offsets from 0xE8010000); the rest read back what was
 * written:
 *
 *   0x00 SYSCFG0   USBE, UPLLE, UCKSEL, DPRPU, DRPD, DCFM, HSE
 *   0x04 SYSSTS0   LNST: J state while attached
 *   0x08 DVSTCTR0  RHST: 2 (full speed) after the bus reset
 *   0x14 CFIFO     the FIFO port: 8/16/32-bit accesses; in 32-bit mode
 *                  (CFIFOSEL.MBW) 16 bits go at 0x16 and 8 bits at 0x17,
 *                  as the stock firmware writes; elsewhere they are lost
 *   0x20 CFIFOSEL  CURPIPE, ISEL (the DCP's direction: 1 = the CPU writes)
 *   0x22 CFIFOCTR  BVAL (send), BCLR (clear), FRDY, DTLN
 *   0x30 INTENB0, 0x36 BRDYENB, 0x38 NRDYENB, 0x3A BEMPENB
 *   0x40 INTSTS0   VBINT, RESM, SOFR, DVST, CTRT, VALID: write 0 to clear;
 *                  VBSTS, DVSQ, CTSQ; BRDY/NRDY/BEMP summaries
 *   0x46 BRDYSTS, 0x48 NRDYSTS, 0x4A BEMPSTS: write 0 to clear a bit
 *   0x50 USBADDR   set by the hardware's own SET_ADDRESS
 *   0x54..0x5A     USBREQ, USBVAL, USBINDX, USBLENG: the last SETUP
 *   0x5E DCPMAXP, 0x60 DCPCTR: PID, CCPL, BSTS
 *   0x64 PIPESEL, 0x68 PIPECFG, 0x6A PIPEBUF, 0x6C PIPEMAXP, 0x6E PIPEPERI
 *   0x70 + 2 (n - 1) PIPEnCTR: PID, ACLRM, BSTS
 *
 * As on the chip, the hardware itself answers SET_ADDRESS (no CTRT) and sets
 * DVSQ to "configured" on SET_CONFIGURATION, which still goes to software;
 * a SETUP sets the DCP's PID to NAK. Each pipe has one buffer of its maximum
 * packet size. Not modelled: D0FIFO/D1FIFO, DMA, double buffering, SOF,
 * suspend. The module reads 0 and ignores writes while STBCR7 bit 1 (MSTP71)
 * stops it. The interrupt goes to GIC ID 73 (USBI0) [INF].
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "qom/object.h"
#include "hw/arm/rz_a1h.h"
#include "hw/arm/rza1h_debug.h"
#include "ic705.h"

OBJECT_DECLARE_SIMPLE_TYPE(UsbfState, IC705_USBF)

#define R_SYSCFG    0x00
#define R_SYSSTS    0x04
#define R_DVSTCTR   0x08
#define R_CFIFO     0x14
#define R_CFIFOSEL  0x20
#define R_CFIFOCTR  0x22
#define R_INTENB0   0x30
#define R_BRDYENB   0x36
#define R_NRDYENB   0x38
#define R_BEMPENB   0x3A
#define R_INTSTS0   0x40
#define R_BRDYSTS   0x46
#define R_NRDYSTS   0x48
#define R_BEMPSTS   0x4A
#define R_USBADDR   0x50
#define R_USBREQ    0x54
#define R_USBVAL    0x56
#define R_USBINDX   0x58
#define R_USBLENG   0x5A
#define R_DCPMAXP   0x5E
#define R_DCPCTR    0x60
#define R_PIPESEL   0x64
#define R_PIPECFG   0x68
#define R_PIPEBUF   0x6A
#define R_PIPEMAXP  0x6C
#define R_PIPEPERI  0x6E
#define R_PIPE1CTR  0x70
#define R_PIPE15CTR 0x8C
#define R_SIZE      0x200

#define SYSCFG_USBE   BIT(0)
#define SYSCFG_DPRPU  BIT(4)
#define SYSCFG_DCFM   BIT(6)

#define INT_VBINT  BIT(15)
#define INT_RESM   BIT(14)
#define INT_SOFR   BIT(13)
#define INT_DVST   BIT(12)
#define INT_CTRT   BIT(11)
#define INT_BEMP   BIT(10)
#define INT_NRDY   BIT(9)
#define INT_BRDY   BIT(8)
#define INT_VBSTS  BIT(7)
#define INT_VALID  BIT(3)
#define INT_W0C    (INT_VBINT | INT_RESM | INT_SOFR | INT_DVST | INT_CTRT | INT_VALID)

#define CTR_BVAL   BIT(15)
#define CTR_BCLR   BIT(14)
#define CTR_FRDY   BIT(13)

#define PCTR_BSTS  BIT(15)
#define PCTR_ACLRM BIT(9)
#define PCTR_SQCLR BIT(8)
#define PCTR_SQSET BIT(7)
#define PCTR_CCPL  BIT(2)
#define PID_BUF    1

#define CFG_TYPE(c)  ((c) >> 14)        /* 1 bulk, 2 interrupt, 3 isochronous */
#define CFG_DIR_IN   BIT(4)             /* 1 = transmit (IN) */
#define CFG_EPNUM(c) ((c) & 0xF)

enum { DV_POWERED, DV_DEFAULT, DV_ADDRESS, DV_CONFIGURED };
enum { CT_IDLE, CT_READ_DATA, CT_READ_STATUS, CT_WRITE_DATA, CT_WRITE_STATUS, CT_NODATA };

#define NPIPES     16                   /* the DCP and PIPE1..PIPE15 */
#define HUB_MS     300                  /* cable and UPWS to VBUS0 */
#define RESET_MS   50                   /* D+ pull-up to the bus reset */
#define STEP_NS    (100 * 1000)         /* the host looks every 100 us */
#define XFER_MS    2000                 /* a control transfer's time limit */
#define RXQ        4096

typedef struct Pipe {
    uint8_t buf[1024];
    unsigned len, rd;
    bool full;              /* IN: handed to the host; OUT: holds a packet */
    uint16_t cfg, bufreg, maxp, peri;
} Pipe;

enum { H_DETACHED, H_WAIT_RESET, H_XFER, H_RUN, H_FAILED };

/* the host's requests, in order */
enum {
    S_DEV64, S_ADDRESS, S_DEV18, S_CFG9, S_CFG, S_LANGS, S_MANUFACTURER,
    S_PRODUCT, S_SET_CONFIG, S_LINE_CODING, S_LINE_STATE, S_DONE,
};

struct UsbfState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    CharFrontend chr;
    QEMUTimer *timer;

    uint16_t reg[R_SIZE / 2];
    uint16_t intsts0, brdysts, nrdysts, bempsts;
    unsigned dvsq, ctsq;
    uint8_t addr;
    Pipe pipe[NPIPES];

    bool cable, hub_power, vbus0;
    bool pin_pending;               /* P3_9 to set once every device is reset */
    int64_t vbus_at;                /* when VBUS0 rises; 0: not pending */

    /* the host */
    int host;
    int64_t at;                     /* when the current wait started */
    int step;
    bool reset_twice;               /* the second reset, as Windows does it */
    bool dcp_data1;                 /* the DCP's data toggle */
    bool fifo_narrow;               /* a narrow write in 32-bit mode ended the data */
    bool host_data1;                /* the one the host expects next */
    uint8_t setup[8];
    const uint8_t *out;             /* control write data */
    uint8_t in[512];                /* control read data */
    unsigned in_len, want, out_done;
    uint8_t dev_desc[18];
    uint8_t cfg_desc[512];
    unsigned cfg_len;
    int ep_in, ep_out, comm_if;
    uint8_t rxq[RXQ];
    unsigned rx_head, rx_tail;
    uint64_t to_host, from_host;
};

static UsbfState *usbf;

static bool clocked(void)
{
    return rza1h_module_clocked(7, BIT(1));     /* MSTP71: USB0 */
}

static uint16_t *reg(UsbfState *s, hwaddr off)
{
    return &s->reg[(off & (R_SIZE - 1)) / 2];
}

static int64_t now_ms(void)
{
    return qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
}

static void kick(UsbfState *s)
{
    if (!timer_pending(s->timer)) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + STEP_NS);
    }
}

/* ------------------------------------------------------------- the chip */

static uint16_t intsts0(UsbfState *s)
{
    uint16_t v = s->intsts0 & INT_W0C;

    if (s->vbus0) {
        v |= INT_VBSTS;
    }
    if (s->brdysts & *reg(s, R_BRDYENB)) {
        v |= INT_BRDY;
    }
    if (s->nrdysts & *reg(s, R_NRDYENB)) {
        v |= INT_NRDY;
    }
    if (s->bempsts & *reg(s, R_BEMPENB)) {
        v |= INT_BEMP;
    }
    return v | s->dvsq << 4 | s->ctsq;
}

static void update_irq(UsbfState *s)
{
    uint16_t sources = INT_VBINT | INT_RESM | INT_SOFR | INT_DVST | INT_CTRT |
                       INT_BEMP | INT_NRDY | INT_BRDY;

    qemu_set_irq(s->irq, !!(intsts0(s) & *reg(s, R_INTENB0) & sources));
}

static void set_int(UsbfState *s, uint16_t bits)
{
    s->intsts0 |= bits;
    update_irq(s);
}

static uint16_t *pipectr(UsbfState *s, int n)
{
    return n == 0 ? reg(s, R_DCPCTR) : reg(s, R_PIPE1CTR + 2 * (n - 1));
}

static int pid(UsbfState *s, int n)
{
    return *pipectr(s, n) & 3;
}

static unsigned maxp(UsbfState *s, int n)
{
    unsigned m = n == 0 ? (*reg(s, R_DCPMAXP) & 0x7F) : (s->pipe[n].maxp & 0x7FF);

    return MIN(MAX(m, 8u), (unsigned)sizeof(s->pipe[n].buf));
}

/* Does the CPU write pipe @n? The DCP's direction is CFIFOSEL.ISEL. */
static bool cpu_writes(UsbfState *s, int n)
{
    if (n == 0) {
        return *reg(s, R_CFIFOSEL) & BIT(5);
    }
    return s->pipe[n].cfg & CFG_DIR_IN;
}

static int curpipe(UsbfState *s)
{
    return *reg(s, R_CFIFOSEL) & 0xF;
}

static void pipe_clear(UsbfState *s, int n)
{
    s->pipe[n].len = s->pipe[n].rd = 0;
    s->pipe[n].full = false;
}

/* the CPU may access the buffer of pipe @n */
static bool ready(UsbfState *s, int n)
{
    return cpu_writes(s, n) ? !s->pipe[n].full : s->pipe[n].full;
}

static uint16_t cfifoctr(UsbfState *s)
{
    int n = curpipe(s);
    Pipe *p = &s->pipe[n];
    unsigned dtln = cpu_writes(s, n) ? p->len : p->len - p->rd;

    return (ready(s, n) ? CTR_FRDY : 0) | (dtln & 0xFFF);
}

static void fifo_write(UsbfState *s, uint32_t v, unsigned size)
{
    int n = curpipe(s);
    Pipe *p = &s->pipe[n];

    if (!cpu_writes(s, n) || p->full) {
        rza1h_debug("usb", "CFIFO write to pipe %d dropped: %s", n,
                    p->full ? "buffer busy" : "a receive pipe");
        return;
    }
    for (unsigned i = 0; i < size && p->len < maxp(s, n); i++) {
        p->buf[p->len++] = v >> (8 * i);
    }
    if (p->len >= maxp(s, n)) {
        p->full = true;                 /* a full packet goes by itself */
        s->fifo_narrow = false;
        kick(s);
    }
}

static uint32_t fifo_read(UsbfState *s, unsigned size)
{
    int n = curpipe(s);
    Pipe *p = &s->pipe[n];
    uint32_t v = 0;

    if (cpu_writes(s, n) || !p->full) {
        return 0;
    }
    for (unsigned i = 0; i < size && p->rd < p->len; i++) {
        v |= (uint32_t)p->buf[p->rd++] << (8 * i);
    }
    if (p->rd >= p->len) {
        pipe_clear(s, n);               /* all read: the buffer is free again */
        kick(s);
    }
    return v;
}

static void bus_reset(UsbfState *s)
{
    rza1h_debug("usb", "bus reset");
    s->dvsq = DV_DEFAULT;
    s->ctsq = CT_IDLE;
    s->addr = 0;
    *reg(s, R_DCPCTR) &= ~3;
    for (int n = 0; n < NPIPES; n++) {
        pipe_clear(s, n);
    }
    set_int(s, INT_DVST);
}

static void apply_cable(UsbfState *s)
{
    bool vbus = s->cable && s->hub_power;

    ic705_set_pin(3, 9, !s->cable);
    if (vbus && !s->vbus0 && !s->vbus_at) {
        s->vbus_at = now_ms() + HUB_MS;
        kick(s);
    } else if (!vbus) {
        s->vbus_at = 0;
        if (s->vbus0) {
            rza1h_debug("usb", "VBUS0 off");
            s->vbus0 = false;
            s->dvsq = DV_POWERED;
            s->ctsq = CT_IDLE;
            s->host = H_DETACHED;
            set_int(s, INT_VBINT);
        }
    }
}

/* board.c: UPWS (P7_13) switches the hub's supply */
void ic705_usbf_hub_power(bool on)
{
    if (usbf && usbf->hub_power != on) {
        rza1h_debug("usb", "hub supply (UPWS) %s", on ? "on" : "off");
        usbf->hub_power = on;
        apply_cable(usbf);
    }
}

static uint16_t read16(UsbfState *s, hwaddr off)
{
    int n;

    switch (off) {
    case R_SYSSTS:
        return s->host >= H_WAIT_RESET && (*reg(s, R_SYSCFG) & SYSCFG_DPRPU) ? 1 : 0;
    case R_DVSTCTR:
        return (*reg(s, R_DVSTCTR) & ~7) | (s->dvsq >= DV_DEFAULT ? 2 : 0);
    case R_CFIFOCTR:
        return cfifoctr(s);
    case R_INTSTS0:
        return intsts0(s);
    /* a pipe's BRDY/BEMP status shows only while it is enabled in
     * BRDYENB/BEMPENB: on the radio a control read with BEMPENB = 0 never
     * saw its BEMP (the stock firmware sets BEMPENB first) */
    case R_BRDYSTS:
        return s->brdysts & *reg(s, R_BRDYENB);
    case R_NRDYSTS:
        return s->nrdysts;
    case R_BEMPSTS:
        return s->bempsts & *reg(s, R_BEMPENB);
    case R_USBADDR:
        return s->addr;
    case R_PIPECFG:
        return s->pipe[*reg(s, R_PIPESEL) & 0xF].cfg;
    case R_PIPEBUF:
        return s->pipe[*reg(s, R_PIPESEL) & 0xF].bufreg;
    case R_PIPEMAXP:
        return s->pipe[*reg(s, R_PIPESEL) & 0xF].maxp;
    case R_PIPEPERI:
        return s->pipe[*reg(s, R_PIPESEL) & 0xF].peri;
    }
    if (off == R_DCPCTR || (off >= R_PIPE1CTR && off <= R_PIPE15CTR)) {
        n = off == R_DCPCTR ? 0 : (off - R_PIPE1CTR) / 2 + 1;
        return (*pipectr(s, n) & ~PCTR_BSTS) | (ready(s, n) ? PCTR_BSTS : 0);
    }
    return *reg(s, off);
}

static uint64_t usbf_read(void *opaque, hwaddr off, unsigned size)
{
    UsbfState *s = opaque;
    uint32_t v;

    if (!clocked()) {
        return 0;
    }
    if (off >= R_CFIFO && off < R_CFIFO + 4) {
        return fifo_read(s, size);
    }
    v = read16(s, off & ~1);
    if (size == 4) {
        v |= (uint32_t)read16(s, (off & ~1) + 2) << 16;
    } else if (size == 1) {
        v = (off & 1) ? v >> 8 : v & 0xFF;
    }
    return v;
}

static void write16(UsbfState *s, hwaddr off, uint16_t v)
{
    Pipe *sel = &s->pipe[*reg(s, R_PIPESEL) & 0xF];
    uint16_t old = *reg(s, off);
    int n;

    switch (off) {
    case R_SYSCFG:
        *reg(s, off) = v;
        if ((old ^ v) & (SYSCFG_USBE | SYSCFG_DPRPU | SYSCFG_DCFM)) {
            rza1h_debug("usb", "SYSCFG0 %04x -> %04x", old, v);
            kick(s);
        }
        return;
    case R_CFIFOCTR:
        n = curpipe(s);
        s->fifo_narrow = false;
        if (v & CTR_BCLR) {
            pipe_clear(s, n);
        }
        if ((v & CTR_BVAL) && cpu_writes(s, n) && !s->pipe[n].full) {
            s->pipe[n].full = true;     /* a short packet, or none */
            kick(s);
        }
        return;
    case R_INTSTS0:
        s->intsts0 &= v | ~INT_W0C;
        break;
    case R_BRDYSTS:
        s->brdysts &= v;
        break;
    case R_NRDYSTS:
        s->nrdysts &= v;
        break;
    case R_BEMPSTS:
        s->bempsts &= v;
        break;
    case R_SYSSTS:
    case R_USBADDR:
    case R_USBREQ:
    case R_USBVAL:
    case R_USBINDX:
    case R_USBLENG:
        return;                         /* read only in function mode */
    case R_PIPECFG:
        sel->cfg = v;
        return;
    case R_PIPEBUF:
        sel->bufreg = v;
        return;
    case R_PIPEMAXP:
        sel->maxp = v;
        return;
    case R_PIPEPERI:
        sel->peri = v;
        return;
    default:
        if (off == R_DCPCTR || (off >= R_PIPE1CTR && off <= R_PIPE15CTR)) {
            n = off == R_DCPCTR ? 0 : (off - R_PIPE1CTR) / 2 + 1;
            if (v & PCTR_ACLRM) {
                pipe_clear(s, n);
            }
            if (n == 0 && (v & PCTR_SQCLR)) {
                s->dcp_data1 = false;
            }
            if (n == 0 && (v & PCTR_SQSET)) {
                s->dcp_data1 = true;
            }
            *reg(s, off) = v & ~(PCTR_BSTS | PCTR_SQCLR | PCTR_SQSET);
            kick(s);
            break;
        }
        *reg(s, off) = v;
        break;
    }
    update_irq(s);
}

static void usbf_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    UsbfState *s = opaque;
    uint16_t old;

    if (!clocked()) {
        return;
    }
    if (getenv("USBF_TRACE_FIFO") && !(off >= R_CFIFO && off < R_CFIFO + 4)) {
        rza1h_debug("usb", "W %02x size %u <- %04llx", (unsigned)off, size,
                    (unsigned long long)value);
    }
    if (off == R_CFIFOSEL) {
        s->fifo_narrow = false;
    }
    if (off >= R_CFIFO && off < R_CFIFO + 4) {
        if (getenv("USBF_TRACE_FIFO")) {
            rza1h_debug("usb", "CFIFO+%u size %u <- %0*llx (CFIFOSEL %04x)", (unsigned)(off - R_CFIFO),
                        size, size * 2, (unsigned long long)value, *reg(s, R_CFIFOSEL));
        }
        unsigned mbw = *reg(s, R_CFIFOSEL) >> 10 & 3;

        /* As the chip on the radio takes a packet's last bytes. In 32-bit
         * mode a narrower access goes to the port's top end, 16 bits at
         * CFIFO + 2, 8 bits at CFIFO + 3 (the stock firmware's way), and
         * only one of them: three bytes as 16 then 8 bits did not arrive.
         * In 8-bit mode each byte goes at CFIFO + 3 (Renesas's own code). */
        if (mbw == 2 && size < 4 && (off - R_CFIFO != 4 - size || s->fifo_narrow)) {
            rza1h_debug("usb", "CFIFO: %u-bit write at CFIFO + %u lost (32-bit mode: one "
                        "16-bit write at + 2 or 8-bit write at + 3 ends a packet)",
                        size * 8, (unsigned)(off - R_CFIFO));
            return;
        }
        if (mbw == 0 && (size != 1 || off - R_CFIFO != 3)) {
            rza1h_debug("usb", "CFIFO: %u-bit write at CFIFO + %u lost (8-bit mode: "
                        "bytes at + 3)", size * 8, (unsigned)(off - R_CFIFO));
            return;
        }
        if (mbw == 2 && size < 4) {
            s->fifo_narrow = true;
        }
        fifo_write(s, value, size);
        return;
    }
    if (size == 4) {
        write16(s, off & ~3, value);
        write16(s, (off & ~3) + 2, value >> 16);
    } else if (size == 2) {
        write16(s, off & ~1, value);
    } else {
        old = read16(s, off & ~1);
        write16(s, off & ~1, (off & 1) ? (old & 0xFF) | value << 8
                                       : (old & 0xFF00) | (value & 0xFF));
    }
}

static const MemoryRegionOps usbf_ops = {
    .read = usbf_read,
    .write = usbf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ------------------------------------------------------------- the host */

static const uint8_t line_coding[7] = { 0x00, 0xC2, 0x01, 0x00, 0, 0, 8 };   /* 115200 8N1 */

static void setup(UsbfState *s, uint8_t type, uint8_t req, uint16_t val,
                  uint16_t idx, uint16_t len, const uint8_t *out)
{
    uint8_t p[8] = { type, req, val, val >> 8, idx, idx >> 8, len, len >> 8 };

    memcpy(s->setup, p, 8);
    s->out = out;
    s->in_len = s->out_done = 0;
    s->want = len;
    s->at = now_ms();
    s->host = H_XFER;

    if (type == 0x00 && req == 5) {     /* SET_ADDRESS: the hardware's own */
        s->addr = val & 0x7F;
        s->dvsq = DV_ADDRESS;
        rza1h_debug("usb", "SET_ADDRESS %d (by the hardware)", s->addr);
        set_int(s, INT_DVST);
        s->ctsq = CT_IDLE;
        s->step++;
        s->want = 0;
        s->setup[0] = 0xFF;             /* nothing in flight */
        return;
    }
    *reg(s, R_USBREQ) = req << 8 | type;
    *reg(s, R_USBVAL) = val;
    *reg(s, R_USBINDX) = idx;
    *reg(s, R_USBLENG) = len;
    *reg(s, R_DCPCTR) &= ~(3 | PCTR_CCPL);     /* PID = NAK */
    pipe_clear(s, 0);
    /* the data stage must start with DATA1; after a SETUP the hardware
     * leaves that to the driver (DCPCTR.SQSET), as the stock firmware and
     * Linux's renesas_usbhs do it */
    s->dcp_data1 = false;
    s->host_data1 = true;
    if (type == 0x00 && req == 9 && val) {
        s->dvsq = DV_CONFIGURED;
        s->intsts0 |= INT_DVST;
    }
    s->ctsq = len == 0 ? CT_NODATA : (type & 0x80) ? CT_READ_DATA : CT_WRITE_DATA;
    rza1h_debug("usb", "SETUP %02x %02x %04x %04x %04x", type, req, val, idx, len);
    set_int(s, INT_VALID | INT_CTRT);
}

static void next_request(UsbfState *s)
{
    const uint8_t *d = s->dev_desc;

    for (;;) {
        switch (s->step) {
        case S_DEV64:
            setup(s, 0x80, 6, 0x0100, 0, 64, NULL);
            return;
        case S_ADDRESS:
            setup(s, 0x00, 5, 1, 0, 0, NULL);
            return;
        case S_DEV18:
            setup(s, 0x80, 6, 0x0100, 0, 18, NULL);
            return;
        case S_CFG9:
            setup(s, 0x80, 6, 0x0200, 0, 9, NULL);
            return;
        case S_CFG:
            setup(s, 0x80, 6, 0x0200, 0, MIN(s->cfg_len, sizeof(s->cfg_desc)), NULL);
            return;
        case S_LANGS:
            setup(s, 0x80, 6, 0x0300, 0, 255, NULL);
            return;
        case S_MANUFACTURER:
        case S_PRODUCT:
            if (d[s->step == S_MANUFACTURER ? 14 : 15]) {
                setup(s, 0x80, 6, 0x0300 | d[s->step == S_MANUFACTURER ? 14 : 15],
                      0x0409, 255, NULL);
                return;
            }
            s->step++;
            continue;
        case S_SET_CONFIG:
            setup(s, 0x00, 9, s->cfg_desc[5], 0, 0, NULL);
            return;
        case S_LINE_CODING:
            if (s->comm_if >= 0) {
                setup(s, 0x21, 0x20, 0, s->comm_if, 7, line_coding);
                return;
            }
            s->step = S_DONE;
            continue;
        case S_LINE_STATE:
            setup(s, 0x21, 0x22, 3, s->comm_if, 0, NULL);   /* DTR, RTS */
            return;
        default:
            rza1h_debug("usb", "enumerated%s", s->ep_in ? "; CDC-ACM serial port open" : "");
            s->host = H_RUN;
            return;
        }
    }
}

static void string_desc(UsbfState *s, const char *what)
{
    char a[64];
    unsigned n = 0;

    for (unsigned i = 2; i + 1 < s->in_len && n < sizeof(a) - 1; i += 2) {
        a[n++] = s->in[i] >= 32 && s->in[i] < 127 && !s->in[i + 1] ? s->in[i] : '?';
    }
    a[n] = 0;
    rza1h_debug("usb", "%s: \"%s\"", what, a);
}

/* the CDC-ACM function in the configuration descriptor */
static void parse_config(UsbfState *s)
{
    int cls = -1, ifnum = -1;

    s->ep_in = s->ep_out = 0;
    s->comm_if = -1;
    for (unsigned i = 0; i + 2 <= s->cfg_len && s->cfg_desc[i] >= 2; i += s->cfg_desc[i]) {
        const uint8_t *d = &s->cfg_desc[i];

        if (d[1] == 4 && i + 9 <= s->cfg_len) {         /* interface */
            ifnum = d[2];
            cls = d[5];
            rza1h_debug("usb", "  interface %d: class %02x/%02x/%02x, %d endpoints",
                        d[2], d[5], d[6], d[7], d[4]);
            if (cls == 2 && d[6] == 2 && s->comm_if < 0) {
                s->comm_if = ifnum;     /* the first CDC-ACM function */
            }
        } else if (d[1] == 5 && i + 7 <= s->cfg_len) {  /* endpoint */
            rza1h_debug("usb", "    endpoint %02x: %s, %d bytes", d[2],
                        (const char *[]){ "control", "isochronous", "bulk", "interrupt" }[d[3] & 3],
                        d[4] | d[5] << 8);
            if (cls == 0x0A && (d[3] & 3) == 2) {
                if ((d[2] & 0x80) && !s->ep_in) {
                    s->ep_in = d[2];
                } else if (!(d[2] & 0x80) && !s->ep_out) {
                    s->ep_out = d[2];
                }
            }
        }
    }
    if (s->comm_if < 0 || !s->ep_in || !s->ep_out) {
        s->comm_if = -1;
        s->ep_in = s->ep_out = 0;
    }
}

static bool request_done(UsbfState *s)
{
    switch (s->step) {
    case S_DEV64:
        if (s->in_len < 8) {
            return false;
        }
        rza1h_debug("usb", "device: control packets of %d bytes", s->in[7]);
        break;
    case S_DEV18:
        if (s->in_len < 18) {
            return false;
        }
        memcpy(s->dev_desc, s->in, 18);
        rza1h_debug("usb", "device: USB %x.%02x, class %02x/%02x/%02x, %04x:%04x, %d configuration(s)",
                    s->in[3], s->in[2], s->in[4], s->in[5], s->in[6],
                    s->in[8] | s->in[9] << 8, s->in[10] | s->in[11] << 8, s->in[17]);
        break;
    case S_CFG9:
        if (s->in_len < 9) {
            return false;
        }
        s->cfg_len = s->in[2] | s->in[3] << 8;
        break;
    case S_CFG:
        if (s->in_len < MIN(s->cfg_len, sizeof(s->cfg_desc))) {
            return false;
        }
        s->cfg_len = s->in_len;
        memcpy(s->cfg_desc, s->in, s->in_len);
        rza1h_debug("usb", "configuration %d: %u bytes, %d interface(s)",
                    s->in[5], s->cfg_len, s->in[4]);
        parse_config(s);
        break;
    case S_MANUFACTURER:
        string_desc(s, "manufacturer");
        break;
    case S_PRODUCT:
        string_desc(s, "product");
        break;
    }
    return true;
}

/* optional requests may fail */
static bool optional(int step)
{
    return step == S_LANGS || step == S_MANUFACTURER || step == S_PRODUCT ||
           step == S_LINE_CODING || step == S_LINE_STATE;
}

static void request_failed(UsbfState *s, const char *why)
{
    rza1h_debug("usb", "request %02x %02x: %s", s->setup[0], s->setup[1], why);
    s->ctsq = CT_IDLE;
    set_int(s, INT_CTRT);
    if (optional(s->step)) {
        s->step++;
        next_request(s);
    } else {
        rza1h_debug("usb", "enumeration failed");
        s->host = H_FAILED;
    }
}

static void control_step(UsbfState *s)
{
    Pipe *dcp = &s->pipe[0];

    if (s->setup[0] == 0xFF) {          /* after SET_ADDRESS */
        next_request(s);
        return;
    }
    if (pid(s, 0) & 2) {
        request_failed(s, "STALL");
        return;
    }
    if (now_ms() - s->at > XFER_MS) {
        request_failed(s, (const char *[]){ "no answer", "no data", "no status",
                                            "data not taken", "no status",
                                            "no status" }[s->ctsq]);
        return;
    }
    switch (s->ctsq) {
    case CT_READ_DATA:
        if (pid(s, 0) == PID_BUF && dcp->full && s->dcp_data1 != s->host_data1) {
            rza1h_debug("usb", "DCP: a DATA0 packet in the data stage; the host "
                        "drops it as a repeat (DCPCTR.SQSET not set?)");
            s->dcp_data1 = !s->dcp_data1;
            pipe_clear(s, 0);
            s->bempsts |= 1;
            update_irq(s);
        } else if (pid(s, 0) == PID_BUF && dcp->full) {
            unsigned n = MIN(dcp->len, s->want - s->in_len);
            bool last;

            s->dcp_data1 = !s->dcp_data1;
            s->host_data1 = !s->host_data1;
            memcpy(s->in + s->in_len, dcp->buf, MIN(n, sizeof(s->in) - s->in_len));
            s->in_len += n;
            last = dcp->len < maxp(s, 0) || s->in_len >= s->want;
            pipe_clear(s, 0);
            s->brdysts |= 1;
            s->bempsts |= 1;
            if (last) {
                s->ctsq = CT_READ_STATUS;
                s->at = now_ms();
                set_int(s, INT_CTRT);
            }
            update_irq(s);
        }
        break;
    case CT_WRITE_DATA:
        if (s->out_done >= s->want) {
            if (!dcp->full) {
                s->ctsq = CT_WRITE_STATUS;
                s->at = now_ms();
                set_int(s, INT_CTRT);
            }
        } else if (pid(s, 0) == PID_BUF && !dcp->full && s->dcp_data1 != s->host_data1) {
            /* the device ACKs a packet with the wrong toggle as a repeat and
             * drops it; the host goes on with the next */
            rza1h_debug("usb", "DCP: the host's DATA%d packet taken for a repeat "
                        "and dropped (DCPCTR.SQSET not set?)", s->host_data1);
            s->out_done += MIN(maxp(s, 0), s->want - s->out_done);
            s->host_data1 = !s->host_data1;
        } else if (pid(s, 0) == PID_BUF && !dcp->full) {
            unsigned n = MIN(maxp(s, 0), s->want - s->out_done);

            s->dcp_data1 = !s->dcp_data1;
            s->host_data1 = !s->host_data1;
            memcpy(dcp->buf, s->out + s->out_done, n);
            dcp->len = n;
            dcp->rd = 0;
            dcp->full = true;
            s->out_done += n;
            s->brdysts |= 1;
            update_irq(s);
        }
        break;
    case CT_READ_STATUS:
    case CT_WRITE_STATUS:
    case CT_NODATA:
        if ((*reg(s, R_DCPCTR) & PCTR_CCPL) && pid(s, 0) == PID_BUF) {
            *reg(s, R_DCPCTR) &= ~PCTR_CCPL;
            s->ctsq = CT_IDLE;
            set_int(s, INT_CTRT);
            if (!request_done(s)) {
                s->ctsq = CT_IDLE;
                request_failed(s, "short data");
                return;
            }
            if (s->step == S_DEV64) {
                /* as Windows (and Linux's "new scheme"): the device
                 * descriptor's first packet, then a second bus reset,
                 * then SET_ADDRESS */
                s->step = S_ADDRESS;
                s->reset_twice = true;
                s->host = H_WAIT_RESET;
                s->at = now_ms();
                return;
            }
            s->step++;
            next_request(s);
        }
        break;
    default:
        break;
    }
}

static int find_pipe(UsbfState *s, int ep)
{
    for (int n = 1; n < NPIPES; n++) {
        uint16_t c = s->pipe[n].cfg;

        if (CFG_TYPE(c) == 1 && CFG_EPNUM(c) == (ep & 0xF) &&
            !!(c & CFG_DIR_IN) == !!(ep & 0x80)) {
            return n;
        }
    }
    return -1;
}

static void bulk_step(UsbfState *s)
{
    int in = find_pipe(s, s->ep_in), out = find_pipe(s, s->ep_out);

    if (in > 0 && pid(s, in) == PID_BUF && s->pipe[in].full) {
        Pipe *p = &s->pipe[in];

        if (qemu_chr_fe_backend_connected(&s->chr) && p->len) {
            qemu_chr_fe_write_all(&s->chr, p->buf, p->len);
        }
        s->to_host += p->len;
        pipe_clear(s, in);
        s->brdysts |= BIT(in);
        s->bempsts |= BIT(in);
        update_irq(s);
    }
    if (out > 0 && pid(s, out) == PID_BUF && !s->pipe[out].full &&
        s->rx_head != s->rx_tail) {
        Pipe *p = &s->pipe[out];
        unsigned n = 0;

        while (n < maxp(s, out) && s->rx_head != s->rx_tail) {
            p->buf[n++] = s->rxq[s->rx_tail++ % RXQ];
        }
        p->len = n;
        p->rd = 0;
        p->full = true;
        s->from_host += n;
        s->brdysts |= BIT(out);
        update_irq(s);
        qemu_chr_fe_accept_input(&s->chr);
    }
}

static void host_tick(void *opaque)
{
    UsbfState *s = opaque;
    uint16_t cfg = *reg(s, R_SYSCFG);
    bool pulled_up = clocked() && (cfg & SYSCFG_USBE) && (cfg & SYSCFG_DPRPU) &&
                     !(cfg & SYSCFG_DCFM);

    if (s->pin_pending) {
        s->pin_pending = false;
        apply_cable(s);
    }
    if (s->vbus_at && now_ms() >= s->vbus_at) {
        s->vbus_at = 0;
        s->vbus0 = true;
        rza1h_debug("usb", "VBUS0 on: the hub has switched port 2 on");
        set_int(s, INT_VBINT);
    }
    if (!s->vbus0) {
        if (s->vbus_at) {
            kick(s);
        }
        return;
    }
    if (!pulled_up && s->host != H_DETACHED) {
        rza1h_debug("usb", "D+ pull-up off: detached");
        s->host = H_DETACHED;
        s->dvsq = DV_POWERED;
        s->ctsq = CT_IDLE;
        set_int(s, INT_DVST);
    }
    switch (s->host) {
    case H_DETACHED:
        if (pulled_up) {
            rza1h_debug("usb", "D+ pull-up on: device attached (full speed)");
            s->host = H_WAIT_RESET;
            s->at = now_ms();
        }
        break;
    case H_WAIT_RESET:
        if (now_ms() - s->at >= RESET_MS) {
            bus_reset(s);
            if (!s->reset_twice) {
                s->step = S_DEV64;
            }
            s->reset_twice = false;
            s->host = H_XFER;
            next_request(s);
        }
        break;
    case H_XFER:
        control_step(s);
        break;
    case H_RUN:
        bulk_step(s);
        break;
    }
    if (s->host != H_FAILED && (s->host != H_DETACHED || pulled_up || s->vbus0)) {
        kick(s);
    }
}

static int chr_can_receive(void *opaque)
{
    UsbfState *s = opaque;

    return RXQ - (s->rx_head - s->rx_tail);
}

static void chr_receive(void *opaque, const uint8_t *buf, int size)
{
    UsbfState *s = opaque;

    for (int i = 0; i < size; i++) {
        s->rxq[s->rx_head++ % RXQ] = buf[i];
    }
    kick(s);
}

static void usbf_reset(DeviceState *dev)
{
    UsbfState *s = IC705_USBF(dev);

    memset(s->reg, 0, sizeof(s->reg));
    memset(s->pipe, 0, sizeof(s->pipe));
    *reg(s, R_DCPMAXP) = 0x40;
    s->intsts0 = s->brdysts = s->nrdysts = s->bempsts = 0;
    s->dvsq = DV_POWERED;
    s->ctsq = CT_IDLE;
    s->addr = 0;
    s->vbus0 = false;
    s->vbus_at = 0;
    s->hub_power = false;
    s->host = H_DETACHED;
    s->pin_pending = true;
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000);
    qemu_set_irq(s->irq, 0);
}

static bool get_cable(Object *obj, Error **errp)
{
    return IC705_USBF(obj)->cable;
}

static void set_cable(Object *obj, bool value, Error **errp)
{
    UsbfState *s = IC705_USBF(obj);

    if (s->cable != value) {
        rza1h_debug("usb", "cable %s", value ? "in" : "out");
        s->cable = value;
        apply_cable(s);
    }
}

static void usbf_realize(DeviceState *dev, Error **errp)
{
    UsbfState *s = IC705_USBF(dev);

    const char *e = getenv("RZA1H_USB_CABLE");

    qemu_chr_fe_set_handlers(&s->chr, chr_can_receive, chr_receive,
                             NULL, NULL, s, NULL, true);
    s->cable = e ? atoi(e) != 0 : qemu_chr_fe_backend_connected(&s->chr);
}

static void usbf_init(Object *obj)
{
    UsbfState *s = IC705_USBF(obj);

    memory_region_init_io(&s->iomem, obj, &usbf_ops, s, TYPE_IC705_USBF, R_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, host_tick, s);
    object_property_add_bool(obj, "cable", get_cable, set_cable);
}

static const Property usbf_properties[] = {
    DEFINE_PROP_CHR("chardev", UsbfState, chr),
};

static void usbf_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = usbf_realize;
    device_class_set_legacy_reset(dc, usbf_reset);
    device_class_set_props(dc, usbf_properties);
}

static const TypeInfo usbf_info = {
    .name          = TYPE_IC705_USBF,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(UsbfState),
    .instance_init = usbf_init,
    .class_init    = usbf_class_init,
};

static void usbf_register_types(void)
{
    type_register_static(&usbf_info);
}

type_init(usbf_register_types)

/* board.c */
void ic705_create_usbf(DeviceState *gic)
{
    DeviceState *dev = qdev_new(TYPE_IC705_USBF);

    object_property_add_child(OBJECT(qdev_get_machine()), "usbf", OBJECT(dev));
    qdev_prop_set_chr(dev, "chardev", qemu_chr_find("usbcdc"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, 0xE8010000, 1);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(gic, 73 - RZA1H_GIC_NUM_INTERNAL));
    usbf = IC705_USBF(dev);
}
