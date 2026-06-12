#pragma once

#include "hardware/i2c.h"

#define SSD1306_I2C_ADDR   0x3C
#define SSD1306_WIDTH      128
#define SSD1306_HEIGHT     64
#define SSD1306_PAGES      (SSD1306_HEIGHT / 8)   /* 8 pages of 8 pixels each */

void ssd1306_init(i2c_inst_t *i2c);
void ssd1306_clear(void);
void ssd1306_puts(uint8_t page, uint8_t col, const char *str);
void ssd1306_flush(void);
