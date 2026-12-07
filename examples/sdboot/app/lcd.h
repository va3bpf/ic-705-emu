/* lcd.c: the IC-705 LCD (480x272 RGB565) as the stock firmware sets it up */
#ifndef SDBOOT_LCD_H
#define SDBOOT_LCD_H

void lcd_on(const void *fb);            /* PWRS, VDC5, pins, panel, backlight */
void lcd_off(void);                     /* backlight off, pins back to GPIO */
void lcd_backlight(unsigned level);     /* 0..415 */

struct lcd_link_stats {
    unsigned sent, acked;               /* frames to the sub-CPU, and good ones */
};
const struct lcd_link_stats *lcd_link_stats(void);

#endif
