/*
 * IC-705 board (board.c): creates this project's RZ/A1H blocks and IC-705
 * devices and wires them to the SoC models of qemu/machine/. rz_a1h.c calls
 * these functions when RZA1H_BOARD=ic705.
 *
 * Pins. gpio.c reports three kinds of change, and this file passes each to
 * the device on that pin (docs/ic705/IO_MAP.md):
 *   output latch (P)     P1_0/P1_1 EEPROM, P2_x Wi-Fi power, P3_4/5/10 touch,
 *                        P5_3 and P7_11 sub-CPU link
 *   direction (PM)       P1_0/P1_1 EEPROM (open drain: input = released)
 *   latch and direction  P11_3 SDPWS: the SD slot's 3.3 V (output high = on)
 *                        P7_15 PWRS: the radio's other supply rails (output
 *                        high = on). The LCD is taken to be on one of them:
 *                        it is dark while the stock firmware is off. Not
 *                        traced on the schematic.
 *   latch and direction  P7_13 UPWS: the USB hub's supply (usbf.c)
 *   input from outside   P8_7 PWRK and P3_9 VBUS, the deep-standby wake-ups;
 *                        usbf.c drives P3_9 with its cable
 * Devices drive RZ input pins with ic705_set_pin(). P11_4 is SD_CD: low with a
 * card in, and low without slot power too (its pull-up goes to the slot's
 * 3.3 V), so a GPIO read of it means something only with SDPWS on.
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "target/arm/cpu-qom.h"
#include "hw/arm/rz_a1h.h"
#include "hw/arm/rza1h_debug.h"
#include "subcpu/stm32l0.h"
#include "ic705.h"

static struct {
    DeviceState *gpio;
    qemu_irq wlan_tint;         /* WI_IRQ = P2_5 = TINT29 */
    QEMUTimer *rtc_tick;
    bool p1_latch[2];           /* EEPROM pins P1_0 SCL, P1_1 SDA */
    bool p1_input[2];
    bool sdpws_latch, sdpws_output;     /* P11_3 */
    bool pwrs_latch, pwrs_output;       /* P7_15 */
    STM32L0State *sub;                  /* NULL without sub-CPU firmware */
} board = { .p1_input = { true, true } };

static qemu_irq gic_in(DeviceState *gic, int id)
{
    return qdev_get_gpio_in(gic, id - RZA1H_GIC_NUM_INTERNAL);
}

void ic705_set_pin(int port, int bit, int level)
{
    if (board.gpio) {
        rza1h_gpio_set_input(board.gpio, port, bit, level);
    }
}

/* wlan.c: WI_IRQ, the pin level and its pin interrupt */
void rza1h_ic705_wlan_irq(int level)
{
    ic705_set_pin(2, 5, level);
    if (board.wlan_tint) {
        qemu_set_irq(board.wlan_tint, level);
    }
}

/* sdhi.c: the SD slot has power while P11_3 drives high. */
static bool sd_slot_powered(void)
{
    return board.sdpws_output && board.sdpws_latch;
}

/* SD_CD on P11_4: high only with slot power and no card. */
static void sd_cd_pin(void)
{
    ic705_set_pin(11, 4, sd_slot_powered() && !rza1h_sdhi_inserted());
}

/* vdc5.c: why the LCD shows nothing, or NULL when it shows a picture. As on
 * the radio: the supply rails (P7_15, PWRS), the 20 RGB and control pins in
 * their LCD functions (P6_8..15 function 6; P10_8..15 and P11_12..15
 * function 5), the panel enabled (P6_7, LCD_ON: J71 pin 6, DISP) and the backlight lit by the
 * sub-CPU (its PWM duty above 0). Without the sub-CPU model nothing drives
 * the backlight, so that check is left out. */
static const char *lcd_dark_reason(void)
{
    static const struct { int port, first, n, func; } pins[] = {
        { 6, 8, 8, 6 }, { 10, 8, 8, 5 }, { 11, 12, 4, 5 },
    };
    static char why[64];

    if (!(board.pwrs_output && board.pwrs_latch)) {
        return "PWRS (P7_15) not driving high";
    }
    if (rza1h_gpio_output_level(8, 15) != 1) {
        return "display unit supply off (LCD_PWS, P8_15 not driving high)";
    }
    for (size_t i = 0; i < ARRAY_SIZE(pins); i++) {
        for (int b = pins[i].first; b < pins[i].first + pins[i].n; b++) {
            int f = rza1h_gpio_pin_function(pins[i].port, b);

            if (f != pins[i].func) {
                snprintf(why, sizeof(why), "P%d_%d in function %d, not %d",
                         pins[i].port, b, f, pins[i].func);
                return why;
            }
        }
    }
    if (rza1h_gpio_output_level(6, 7) != 1) {
        return "panel not enabled (P6_7 not driving high)";
    }
    if (board.sub && stm32l0_backlight(board.sub) == 0) {
        return "backlight off (sub-CPU TIM2 CCR1 0)";
    }
    return NULL;
}

static void sd_cd_changed(bool inserted)
{
    sd_cd_pin();
}

/* The EEPROM pins are open drain: low only while an output (PM = 0) with a
 * low latch, and the EEPROM itself may pull SDA low (eeprom.c). */
static void eeprom_pins_changed(void)
{
    bool scl = board.p1_input[0] || board.p1_latch[0];
    bool sda = board.p1_input[1] || board.p1_latch[1];
    bool eeprom_sda = ic705_eeprom_bitbang(scl, sda);

    ic705_set_pin(1, 0, scl);
    ic705_set_pin(1, 1, sda && eeprom_sda);
}

/* The link's request lines to the sub-CPU (SCTRG P7_11, SCTXD P5_3) follow
 * the RZ only while it drives them as port-mode outputs; otherwise (inputs
 * after a reset, or SCIF3's TxD between frames) they idle high. */
static void link_line(int port, int bit)
{
    static int last[2] = { 1, 1 };
    int i = port == 7 ? 0 : 1;
    int level = rza1h_gpio_output_level(port, bit);

    if (level < 0) {
        level = 1;
    }
    if (level != last[i]) {
        last[i] = level;
        ic705_subcpu_link_pin(port, bit, level);
    }
}

static bool is_link_line(int port, int bit)
{
    return (port == 7 && bit == 11) || (port == 5 && bit == 3);
}

static void output_changed(int port, int bit, int level)
{
    if (port == 7 && bit == 15) {
        board.pwrs_latch = level;
    }
    if (port == 1 && bit <= 1) {
        board.p1_latch[bit] = level;
        eeprom_pins_changed();
    } else if (port == 2) {
        rza1h_ic705_wlan_pin(bit, level);
    } else if (port == 3 && (bit == 4 || bit == 5 || bit == 10)) {
        ic705_touch_pin(bit, level);
    } else if (port == 11 && bit == 3) {
        board.sdpws_latch = level;
        sd_cd_pin();
    } else if (is_link_line(port, bit)) {
        link_line(port, bit);
    }
    if (port == 7 && bit == 13) {
        ic705_usbf_hub_power(rza1h_gpio_output_level(7, 13) == 1);
    }
}

static void direction_changed(int port, int bit, int input)
{
    if (port == 1 && bit <= 1) {
        board.p1_input[bit] = input;
        eeprom_pins_changed();
    } else if (port == 11 && bit == 3) {
        board.sdpws_output = !input;
        sd_cd_pin();
    } else if (port == 7 && bit == 15) {
        board.pwrs_output = !input;
    } else if (is_link_line(port, bit)) {
        link_line(port, bit);
    }
    if (port == 7 && bit == 13) {
        ic705_usbf_hub_power(rza1h_gpio_output_level(7, 13) == 1);
    }
}

/* riic.c: populate the IC-705's I2C buses. RIIC0: the settings EEPROM at
 * 0x50..0x53. RIIC1: the RX-8803 RTC at 0x32 and the BQ25713 charger at 0x6B.
 * RIIC2 is unused. */
void ic705_i2c_devices(int channel, I2CBus *bus)
{
    if (channel == 0) {
        ic705_eeprom_create(bus);
    } else if (channel == 1) {
        i2c_slave_create_simple(bus, "rx8803", 0x32);
        i2c_slave_create_simple(bus, TYPE_BQ25713, 0x6B);
    }
}

/* riic.c: whether a written byte starts a device write cycle that keeps the
 * bus busy (an EEPROM page write). Only RIIC0 has the EEPROM; the RTC and
 * the charger on RIIC1 take the next transaction at once. On the IC-7300
 * every bus keeps the write cycle. */
bool ic705_i2c_write_cycle(int channel)
{
    return !rza1h_board_ic705() || channel == 0;
}

/* The RX-8803 RTC's 1 Hz interrupt on IRQ0: the firmware polls IRQRR bit 0
 * and then reads the time over RIIC1 [FW 0x200E4588, 0x200E3B98]. */
static void rtc_second(void *opaque)
{
    rza1h_gpio_ext_irq(board.gpio, 0);
    timer_mod(board.rtc_tick, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND);
}

void ic705_board_init(MachineState *machine, ARMCPU *cpu, DeviceState *gic,
                      DeviceState *gpio, DeviceState *scif3)
{
    const char *subcpu_fw = getenv("RZA1H_SUBCPU_FW");

    board.gpio = gpio;
    board.wlan_tint = gic_in(gic, RZA1H_TINT_IRQ(29));
    rza1h_gpio_out_hook = output_changed;
    rza1h_gpio_pm_hook = direction_changed;
    rza1h_gpio_pin_hook = ic705_power_pin;
    rza1h_sdhi_slot_powered = sd_slot_powered;
    rza1h_sdhi_cd_hook = sd_cd_changed;
    rza1h_vdc5_panel_dark = lcd_dark_reason;
    ic705_power_init(cpu);
    ic705_touch_init(OBJECT(machine));
    ic705_panel_input_init(gpio);
    ic705_create_usbf(gic);
    board.rtc_tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, rtc_second, NULL);
    timer_mod(board.rtc_tick, NANOSECONDS_PER_SECOND);

    if (subcpu_fw) {            /* STM32L0 running Icom's own sub-CPU firmware */
        DeviceState *sub = qdev_new(TYPE_STM32L0);

        object_property_add_child(OBJECT(machine), "subcpu", OBJECT(sub));
        qdev_prop_set_string(sub, "firmware", subcpu_fw);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sub), &error_fatal);
        board.sub = STM32L0(sub);
        ic705_subcpu_link_init(board.sub, scif3);
    }
}

/* ------------------------------------- this project's RZ/A1H blocks */

void ic705_create_mtu2(DeviceState *gic)
{
    DeviceState *mtu2 = qdev_new(TYPE_RZA1H_MTU2G);

    object_property_add_child(OBJECT(qdev_get_machine()), "mtu2", OBJECT(mtu2));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(mtu2), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(mtu2), 0, RZA1H_MTU2_BASE, 0);
    for (int ch = 0; ch < 5; ch++) {
        for (int ev = 0; ev < 5; ev++) {
            int id = rza1h_mtu2_irq_id(ch, ev);

            if (id >= 0) {
                sysbus_connect_irq(SYS_BUS_DEVICE(mtu2), ch * 5 + ev, gic_in(gic, id));
            }
        }
    }
}

void ic705_create_dmac_ch8_15(DeviceState *gic)
{
    DeviceState *dmac = qdev_new(TYPE_RZA1H_DMAC_HI);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dmac), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dmac), 0, RZA1H_DMAC_BASE + 0x400, 0);
    for (int i = 0; i < 8; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dmac), i, gic_in(gic, RZA1H_DMAC_CH0_IRQ + 8 + i));
    }
}

void ic705_create_rspi(DeviceState *gic)
{
    for (int ch = 0; ch < 5; ch++) {
        DeviceState *rspi = qdev_new(TYPE_RZA1H_RSPI);

        qdev_prop_set_uint32(rspi, "channel", ch);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(rspi), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rspi), 0, 0xE800C800 + ch * 0x800, 0);
        sysbus_connect_irq(SYS_BUS_DEVICE(rspi), 0, gic_in(gic, 271 + 3 * ch));  /* SPRI */
        sysbus_connect_irq(SYS_BUS_DEVICE(rspi), 1, gic_in(gic, 272 + 3 * ch));  /* SPTI */
    }
    /* DV DSP on RSPI0, Wi-Fi on RSPI1, Wi-Fi flash on RSPI2, main DSP on RSPI3,
     * DSP/FPGA flash on RSPI4 */
    ic705_spi_flash_attach(4, getenv("RZA1H_RSPI4_FLASH"));
    ic705_wlan_flash_attach(2, getenv("RZA1H_RSPI2_FLASH"));
    ic705_dv_dsp_attach(0);
    ic705_wlan_attach(1);
    ic705_dsp_attach(3);
}
