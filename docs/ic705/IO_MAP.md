# IC-705 I/O map

One table of who drives what, with the net names of the service manual
(S-15707XZ-C1, page numbers of the owner's PDF). Every row says where it comes
from:

- **[SM]** service manual schematic. Main-CPU rows pair the net, the BGA ball
  and the port label of page 85. The labels sit half a row below their pin;
  the pairing was checked against the three [FW] rows below.
- **[FW]** observed with the stock Icom firmware in the emulator.
- **[VM]** behaviour of the emulator model.
- **[INF]** inferred, not checked.

Sources: p76/p77 block diagrams, p78 front unit, p80 MAIN UNIT (1/8) power,
p85 main CPU (IC701), p86 sub-CPU (IC901, MAIN UNIT 7/8).

## Power tree

```
DCIN ──diode──┐
              ├── VCC ── IC1 TPS62110 ── H5R3V ──┬── IC2 ADP2370 ── H3R3V   always on
battery ─ Q8 ─┘   (EN=VIN)                       └── IC3 ADP2370 ── H1R18V  always on
   (Q8 and the charger, IC2/Q6/Q7 "CTRL BATT", switch the battery)

PWRS (RZ P7_15) ── IC31 +5V (5VA), IC41/IC501/IC201/IC502 DC-DCs (1.8, 1.2,
                   FPGA 1.0 V), IC351/IC411 3.3 V, IC353 2.8 V
```

- Both CPUs run from **H3R3V** [SM p80, p86]: IC901 VDD/VDDA/VDDIO2 and the
  RZ/A1H 3.3 V I/O. IC1 has EN tied to VIN, and IC2/IC3 take EN from their
  input, so the rail is on whenever a battery or external DC is present. No
  CPU holds it on, and nothing else needs to.
- "Off" is: PWRS low (the radio's other rails off), then the RZ/A1H in deep
  standby. The sub-CPU stays powered and sleeps in STOP.

## Front-panel LEDs

Each LED is switched by one transistor on the front unit, from one net
[SM p77, p78]:

| LED | Driver | Net | Source | Evidence |
|---|---|---|---|---|
| POWER | Q81 | PWRDS | RZ **P10_3** (ball AB5), high = on | [SM] [FW]: P10_3 = 1 while on, 0 in deep standby |
| Standby | Q82 | STBYDS | RZ P10_2 (Y6) | [SM]; an input (off) in deep standby [FW] |
| TX | Q101 | TDS | sub **PA12** (B8) | [SM]; sub firmware `0x80002E0` bit 1 |
| RX | Q102 | RDS | sub **PA11** (C8) | [SM]; sub firmware `0x80002E0` bit 0 |
| CHARGE | Q111 | BATTDS | RZ P10_5 (N20) | [SM]; charging is not modelled |

So the POWER, Standby and CHARGE LEDs belong to the main CPU; only TX and RX
belong to the sub-CPU. The remote panel reads the RZ latches from the
`/machine/gpio` property `odr` and the sub-CPU's from `/machine/subcpu` `odr`.

## Main CPU (RZ/A1H, IC701)

| Port | Ball | Net | Dir | Function | Evidence |
|---|---|---|---|---|---|
| P1_0, P1_1 | | (EEPROM SCL/SDA) | io | settings EEPROM; RIIC0 for writes, bit-banged reads | [FW] [VM] |
| P1_2, P1_3 | B18, A18 | RTC_SCL, RTC_SDA | io | RIIC1: RX-8803 RTC (0x32), BQ25713 charger (0x6B), MAX14656 USB charger detector | [SM] p85/p87 [FW] |
| P1_6 | A17 | TCON | | | [SM] |
| P1_7 | B16 | SCEN | | | [SM] |
| P3_4/5/6/10/11/12 | | (touch) | io | TSC2046 touch ADC: DCLK, DIN, DOUT, /CS, BUSY, /PENIRQ | [FW] [VM] |
| P3_9 | W20 | VBUS | in | the USB socket's VBUS, low = cable in; deep-standby cancel source. The stock firmware switches UPWS on when it goes low | [SM] [FW] [VM] |
| P4_9 | K21 | SCTXS | | to sub PB6 (role unknown) | [SM] |
| P5_2 | A10 | SCSCK | out | SCIF3 clock → sub PB3 (SPI1 SCK) | [SM] [VM] |
| P5_3 | B10 | SCTXD | out | SCIF3 TxD → sub PB5 (SPI1 MOSI); between transfers a GPIO, low = "send me your data" | [SM] [FW] [VM] |
| P5_4 | C11 | SCRXD | in | SCIF3 RxD ← sub PB4 (SPI1 MISO); between transfers a GPIO, low = "sub has data" | [SM] [FW] [VM] |
| P5_5 | C10 | MICPTT | in | microphone PTT. The firmware transmits while it reads the pin high (TX LED on, DSP TX words); the emulator idles it low. Set it over QMP with `qom-set /machine/gpio pins 5_5=1` | [SM] p85, [VM] |
| P5_6 | A9 | BTPTT | in | Bluetooth headset PTT; not tested | [SM] p85 |
| P5_10 | B7 | USB_INT | in | MAX14656 interrupt | [SM] p85/p87 |
| P6_0 | | (serial data) | out | port-6 serial chain data, bit-banged through PSR6 by DMA channel 10 under MTU2 pacing; the emulator does not log it | [FW] [VM] |
| P6_1 | | (serial clock) | out | port-6 serial chain clock | [FW] [VM] |
| P6_2 | | (strobe) | out | latches the 40-bit frame: preamp, ATT, TX/RX path, band filters | [FW] [VM] |
| P6_3 | | (strobe) | out | DAC 1 (8 channels; channel 0 = TX drive level) | [FW] [VM] |
| P6_5 | | (strobe) | out | latches the 24-bit frame (changes with the VHF/UHF band) | [FW] [VM] |
| P6_6 | | (strobe) | out | DAC 2 (8 channels) | [FW] [VM] |
| P6_7 | D1 | LCD_ON | out | → display unit J71 pin 6 (DISP): high = panel on | [SM] p80/p85 [FW] |
| P7_9 | K1 | SCACK | in | ← sub PB7, low = sub acknowledges a request | [SM] [FW] [VM] |
| P7_11 | L2 | SCTRG | out | → sub PC13 (EXTI13), low = transfer request; wakes the sub from STOP | [SM] [FW] [VM] |
| P7_13 | N1 | UPWS | out | high = USB hub and audio codec supply (USB3R3V) on, via Q1191/Q1192 | [SM] p85/p87 [FW] |
| P7_15 | N3 | PWRS | out | high = radio supply rails on | [SM] [FW]: 1 on, 0 off |
| P8_0/1, P8_8/9, P8_10/11 | | (encoders) | in | TWIN PBT, AF/RF-SQL, MULTI quadrature encoders | [FW] [VM] |
| P8_7 | U4 | PWRK | in | POWER key, low = pressed, 47k pull-up to H3R3VM; deep-standby cancel factor 10 | [SM] [FW] [VM] |
| P8_15 | AA1 | LCD_PWS | out | → display unit J71 pin 26: its supply, high while on | [SM] p80/p85 [FW] |
| P10_2 | Y6 | STBYDS | out | Standby LED (Q82) | [SM] |
| P10_3 | AB5 | PWRDS | out | POWER LED (Q81), high = on | [SM] [FW] |
| P10_5 | N20 | BATTDS | out | CHARGE LED (Q111) | [SM] |
| P10_6 | N21 | RESL | out | reset line, high while on (IC111 RESET on p80) | [SM] [FW] |
| P10_7 | M22 | SCRES | out | sub-CPU reset (IC901 NRST side) | [SM], [INF] for the target pin |
| SCIF3 | | | | clock-synchronous SPI master of the sub's SPI1 | [FW] [VM] |
| MTU2 ch1 | | (main dial) | in | phase counting | [FW] [VM] |
| P1_8 AN0 | AA17 | PHOTOL | ain | light sensor, higher = brighter; the automatic backlight (see below) | [SM] [FW] [VM] |
| P1_9 AN1 | AB18 | IDL | ain | drain current sense | [SM], [INF] for the meaning |
| P1_10 AN2 | Y17 | FORL | ain | forward power | [SM] |
| P1_11 AN3 | AA18 | REFL | ain | reflected power | [SM] |
| P1_12 AN4 | AB19 | SKYS | ain | key ladder (see [BOARD.md](BOARD.md)) | [SM] [FW] |
| P1_13 AN5 | Y18 | DSHK | ain | key ladder | [SM] [FW] |
| P1_14 AN6 | AA19 | MUDL | ain | microphone UP/DN, V/M ladder | [SM] [FW] [VM] |
| P1_15 AN7 | Y19 | BTVIN | ain | battery voltage: battery + -> R26 1M -> BTVIN -> R27 560k -> GND (PA-A unit), then R812 1k (main unit); BTVIN = 0.359 x V_BAT | [SM] [VM] |

## USB socket [SM p87]

```
USB socket ─ IC1251 MAX14656 ─ IC1221 TUSB2046 hub ─┬─ port 2: RZ USB0 (USB_0P/0M, VBUS0)
                                                     └─ port 4: IC1191 PCM2901 audio codec
```

- The hub and the codec run from USB3R3V, switched from H3R3V by UPWS
  (P7_13). The stock firmware turns UPWS on when P3_9 goes low [FW].
- The TUSB2046 is a USB 1.1 hub: USB0 attaches at full speed.
- VBUS0 (the RZ's USB0 VBUS pin) comes from the hub's port-2 power switch
  (PWRON2 → Q1221), so it rises only after the host has configured the hub.
- MAX14656: charger detection and the socket's D+/D- switch, on RIIC1, its
  interrupt on P5_10. The stock firmware never addresses it on the bus [FW];
  data passes without set-up.
- USB0 start-up in the stock firmware [FW]: STBCR7 = 0xFD (USB0 clocked,
  USB1 not), `BUSWAIT = 3`, `SUSPMODE = 0`, `SYSCFG0 = UPLLE`, wait,
  `SUSPMODE = SUSM`, `SYSCFG0 |= USBE`, interrupt enables cleared, then
  `INTENB0 = 0xDF00`, waiting for VBUS. It enumerates as 0C26:0036
  "Icom Inc." "IC-705": two CDC-ACM functions behind an interface
  association. The emulator models USB0 and a host (`qemu/ic705/usbf.c`).

## Sub-CPU (STM32L051R8H6, IC901) [SM p86]

| Pin | Ball | Net | Function |
|---|---|---|---|
| PA0, PA1, PC4, PC5 | | KI0..KI3 | front-panel key ladders (ADC ch0, ch1, ch14, ch15); PC5 = KI3 read from the schematic, the others [INF] |
| PA8 | D7 | FP_CLK | front-unit serial clock |
| PA9 | C7 | FP_TXD | front-unit serial data |
| PA10 | C6 | FP_STB | front-unit serial strobe. FP_CLK/FP_TXD are USART1; after each frequency change the sub sends the frequency in Hz as 4 bytes, big-endian (`00 d7 38 ea` = 14 104 810), then pulses FP_STB [VM] |
| PA11 | C8 | RDS | RX LED (Q102) |
| PA12 | B8 | TDS | TX LED (Q101) |
| PA13, PA14 | A8, A7 | SWDIO, SWCLK | debug |
| PA15 | A6 | BKLV | backlight level |
| PB3 | A5 | SCSCK | SPI1 SCK ← RZ P5_2 |
| PB4 | A4 | SCRXD | SPI1 MISO → RZ P5_4; GPIO "I have data" between transfers |
| PB5 | C4 | SCTXD | SPI1 MOSI ← RZ P5_3; GPIO "send" request between transfers |
| PB6 | D3 | SCTXS | ← RZ P4_9 |
| PB7 | C3 | SCACK | → RZ P7_9, low = acknowledge |
| PB8, PB9 | B3, A3 | IMS0, IMS1 | |
| PC0, PC1, PC2 | E3, E2, F2 | IMR0..IMR2 | |
| PB14, PB15 | F8, F7 | IMS6, IMS7 | |
| PC9 | D8 | PCK | |
| PC10 | B7 | PDAT | serial data, with PLSTB |
| PC11 | B6 | PLSTB | strobe; toggles in bursts right after power on [VM] |
| PC12 | C5 | RESPL | to MAIN UNIT 1/8 and the PA unit (J51 pin 33): a reset line, **not an LED** |
| PC13 | A2 | SCTRG | EXTI13 ← RZ P7_11, request and STOP wake |
| PC14 | A1 | EXTSPK | |
| PC15 | B1 | XFCK | XFC key, low = pressed |
| PH1 | D1 | BTHOP | Bluetooth module power |
| PH0 | C1 | BT_TEST | |

## ARM ↔ sub-CPU link

Wiring as above. One transfer [FW] [VM]:

1. ARM drives SCTRG (P7_11) low. The sub wakes on EXTI13, arms SPI1 DMA and
   pulls SCACK (P7_9) low.
2. ARM clocks the frame out on SCIF3 (synchronous mode, TE only).
3. ARM releases SCTRG; the sub releases SCACK and acts on the frame.

The sub announces data by pulling SCRXD (P5_4) low; the ARM fetches it with
SCTXD (P5_3) low and RE-only clocking. Frames: `fb <cmd> <cmd> fe` commands
and `fc <index> <bytes…> fe` writes into the sub's register block. Seen at
power on: `fb a4`, `fc 02 04`, `fc 0c 3f`, `fb a3`, `fb a1`, `fc 02 04`,
`fc 00 …` (24 bytes). At power off: `fc 00 00 00 00`, `fb a3`. After the
power-on block the sub raises PC11 bursts and PC12 (RESPL); after the off
frames it drops them.

### The sub's register block

Read in the sub image [FW]: the `fc` handler at `0x08003a80` stores into
22 bytes at `0x200001b0`; a data byte `ff x` stands for `0xF0 | x`, so the
values `f0`..`ff` never appear bare.

| Reg | Meaning |
| --- | --- |
| 0, 1 | backlight: TIM2 CCR1, big-endian, capped at 416 (`0x080049c6`) |
| 2 | outputs, applied on every pass of the main loop (`0x08004356`): bit 0 RDS (RX LED, PA11), 1 TDS (TX LED, PA12), 2 TEMP_PWS (PB2, thermistor supply; service manual p86, R908), 3 BT_TEST (PH0), 4 BTHOP (PH1). The ARM keeps it at `0x04` |
| 3 | duplex: bit 1 shift on, bit 2 minus |
| 4, 5 | duplex shift, BCD |
| 6..10 | frequency, BCD; the sub picks the band from it (`0x08004938`) |
| 11..13 | one bit per request for data back: ADC readings such as VIN, THML, ALCL, and status |
| 14..21 | front-panel key-ladder thresholds, ADC value >> 2: no key above reg 14; key 4 from reg 16 to reg 15, key 3 from 18 to 17, key 2 from 20 to 19, key 1 up to 21; between the bands, no key (`0x08004714`) |

The stock power-on block writes `e6 cc b9 8d 74 48 35 19` to 14..21,
`0c 3f 03` to 11..13 and zeros to 0..10; a later copy has `04 00 00` in
11..13. The level frame `fc 01 7e 04 fe` writes only reg 1 (and reg 2), so
levels above 255 need reg 0 too.

### Automatic backlight

The stock firmware [FW] reads the eight AN channels in scan mode
(`0x2011df28`): AN0 (PHOTOL) >> 6 into `0x203e1e86`. With the automatic
backlight on (`0x20061bfc`), it then works out the level as follows (the
example program `examples/sdboot/app/lcd.c` does the same):

1. 10-bit reading 0, 50, 800, 1023 → light 0, 400, 1150, 3000, linear
   in between.
2. Filtered: new = old + k·(reading − old) on ×64 fixed point, k = 97/1024
   when brighter (rounded up), 10/1024 when darker. At power-on the filter
   starts from the manual level (`0x20061618`).
3. Light 0..3000 → PWM 25..768 (calibration at `0x203e8dc5`, defaults when
   out of range), at most 415, then rounded up to the next step of the
   256-step curve at `0x202e057c` (1..128, then every 2nd to 316, then every
   3rd to 415). The sub turns 415 into 416, fully on.

One step every 0.1 s [VM]. With the automatic backlight off the level is
the curve entry of the user setting.

Measured in the emulator, stock 705E140 with the automatic backlight on
[VM] (`RZA1H_DEBUG=backlight` logs TIM2 CCR1; QMP `qom-set /machine/adc
vals 0=N` sets the sensor): AN0 768 (the emulator's default) → 302,
1023 → 346, 388, 416 in three steps, 0 → down about 10 % of the way per
second (412, 409, 403, … 83 after 18 s), 300 → 186. All of it is what the
steps above give with the defaults 25 and 768.

## Corrections to earlier notes

- The panel used to show the POWER LED from sub PC12 and CHARGING from sub
  PC6. PC12 is RESPL and the LEDs come from PWRDS and BATTDS on the RZ.
  `examples/power` lit "POWER" only because it sent the sub the RESPL frames.
- Earlier notes called P5_3/P5_4 "RX request" and "sub has data" lines. They
  are SCIF3 TxD/RxD (SCTXD/SCRXD) that both sides use as GPIOs between
  transfers.
