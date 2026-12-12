/* lcd.c: the IC-705 LCD (480x272 RGB565) as the stock firmware sets it up */
#ifndef SDBOOT_LCD_H
#define SDBOOT_LCD_H

void lcd_on(const void *fb);            /* PWRS, VDC5, pins, panel, backlight */
void lcd_off(void);                     /* backlight off, pins back to GPIO */
void lcd_backlight(unsigned level);     /* 0..416 */
unsigned lcd_backlight_level(void);     /* the last level sent */
unsigned lcd_light(void);               /* the light sensor, 0..1023 */
/* Backlight from the light sensor, as the stock firmware: call every 0.1 s.
 * @first: take the reading as it is, unfiltered (lcd_on does this). */
void lcd_auto_backlight(int first);

struct lcd_link_stats {
    unsigned sent, acked;               /* frames to the sub-CPU, and good ones */
};
const struct lcd_link_stats *lcd_link_stats(void);

#endif
