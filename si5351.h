#ifndef SI5351_H
#define SI5351_H

#include <stdint.h>
#include <stdbool.h>
#include "hardware/i2c.h"

// Si5351a I2C address
#define SI5351_I2C_ADDR 0x60

// Function declarations
bool si5351_init(i2c_inst_t *i2c);
void si5351_write_reg(i2c_inst_t *i2c, uint8_t reg, uint8_t val);
uint8_t si5351_read_reg(i2c_inst_t *i2c, uint8_t reg);
uint32_t si5351_set_freq_integer(i2c_inst_t *i2c, uint32_t freq_hz);

// Set CLK2 to freq_hz using PLLB (independent of PLLA used by CLK0/CLK1).
// Used to provide SCKI to the PCM1808 (24.576 MHz for 512fs @ 48 kHz).
// Returns the actual frequency achieved, or 0 on failure.
uint32_t si5351_set_clk2_hz(i2c_inst_t *i2c, uint32_t freq_hz);

#endif
