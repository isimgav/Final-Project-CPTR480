#include "si5351.h"
#include <stdio.h>
#include <stdint.h>
#include <limits.h>

// Write to a Si5351a register via I2C
void si5351_write_reg(i2c_inst_t *i2c, uint8_t reg, uint8_t val) {
    uint8_t buf[2] = {reg, val};
    i2c_write_blocking(i2c, SI5351_I2C_ADDR, buf, 2, false);
}

// Read from a Si5351a register via I2C
uint8_t si5351_read_reg(i2c_inst_t *i2c, uint8_t reg) {
    uint8_t buf = reg;
    i2c_write_blocking(i2c, SI5351_I2C_ADDR, &buf, 1, true);  // true = repeated start
    i2c_read_blocking(i2c, SI5351_I2C_ADDR, &buf, 1, false);
    return buf;
}

// Initialize the Si5351a
bool si5351_init(i2c_inst_t *i2c) {
    // Step 1: Disable all outputs (register 3, all bits set)
    si5351_write_reg(i2c, 3, 0xFF);

    // Step 2: Set internal load capacitance (register 183, crystal load = 10 pF)
    // Register 183 bit 7:6 = 10 for 10 pF load
    si5351_write_reg(i2c, 183, 0x80);

    // Step 3: Wait for SYS_INIT (register 0, bit 7) to clear
    // This indicates the device has finished its internal startup sequence
    uint32_t timeout = 1000000;  // ~1 second timeout
    while (timeout--) {
        uint8_t reg0 = si5351_read_reg(i2c, 0);
        if ((reg0 & 0x80) == 0) {
            // SYS_INIT cleared, device is ready
            printf("Si5351a initialized. Register 0 = 0x%02X\n", reg0);
            return true;
        }
    }

    printf("Si5351a init timeout waiting for SYS_INIT to clear\n");
    return false;
}

// Write multi-byte register sequence (used for PLL and MS registers)
static void si5351_write_regs(i2c_inst_t *i2c, uint8_t start_reg, const uint8_t *vals, uint8_t count) {
    uint8_t buf[9];  // max 1 address + 8 data bytes
    buf[0] = start_reg;
    for (int i = 0; i < count; i++) {
        buf[i + 1] = vals[i];
    }
    i2c_write_blocking(i2c, SI5351_I2C_ADDR, buf, count + 1, false);
}

// Set frequency using integer PLL and multisynth dividers
// Returns the actual frequency achieved (exact for integer pairs).
// Returns 0 if no valid even-M integer pair exists in the VCO range.
uint32_t si5351_set_freq_integer(i2c_inst_t *i2c, uint32_t freq_hz) {
    const uint32_t xtal = 24576000;
    int best_n = 0, best_m = 0;
    uint32_t best_err = UINT32_MAX;

    // Search for best N (PLL multiplier) and M (MS divider) pair
    for (int n = 25; n <= 36; n++) {
        uint32_t vco = xtal * n;
        if (vco < 600000000 || vco > 900000000) continue;  // VCO range check
        for (int m = 26; m <= 127; m += 2) {   // even M only — 50% duty cycle
            uint32_t f = vco / m;
            uint32_t err = (f > freq_hz) ? f - freq_hz : freq_hz - f;
            if (err < best_err) { best_err = err; best_n = n; best_m = m; }
        }
    }
    if (best_n == 0) return 0;   // not achievable in integer mode

    printf("Setting frequency: N=%d, M=%d, VCO=%u MHz\n", best_n, best_m, (unsigned)(xtal * best_n / 1000000));

    // AN619 register layout for an 8-byte MSNA / MSx block, integer mode
    // (P1 = 128*X - 512, P2 = 0, P3 = 1):
    //   +0: P3[15:8]
    //   +1: P3[7:0]
    //   +2: reserved/RDIV/DIVBY4 (=0) | P1[17:16]
    //   +3: P1[15:8]
    //   +4: P1[7:0]
    //   +5: P3[19:16] | P2[19:16]   (=0 in integer mode)
    //   +6: P2[15:8]                (=0)
    //   +7: P2[7:0]                 (=0)

    uint32_t p1_pll = 128 * best_n - 512;
    uint8_t pll_regs[8] = {
        0x00,                            // P3[15:8]
        0x01,                            // P3[7:0]   (P3 = 1)
        (p1_pll >> 16) & 0x03,           // P1[17:16]
        (p1_pll >> 8)  & 0xFF,           // P1[15:8]
        (p1_pll)       & 0xFF,           // P1[7:0]
        0x00,                            // P3[19:16] | P2[19:16]
        0x00,                            // P2[15:8]
        0x00                             // P2[7:0]
    };

    // Write PLL A registers (MSNA, regs 26–33)
    si5351_write_regs(i2c, 26, pll_regs, 8);

    uint32_t p1_ms = 128 * best_m - 512;
    uint8_t ms_regs[8] = {
        0x00,                            // P3[15:8]
        0x01,                            // P3[7:0]   (P3 = 1)
        (p1_ms >> 16) & 0x03,            // RDIV=0, DIVBY4=00, P1[17:16]
        (p1_ms >> 8)  & 0xFF,            // P1[15:8]
        (p1_ms)       & 0xFF,            // P1[7:0]
        0x00,                            // P3[19:16] | P2[19:16]
        0x00,                            // P2[15:8]
        0x00                             // P2[7:0]
    };

    // Write MS0 registers (42–49) for CLK0 (I channel)
    si5351_write_regs(i2c, 42, ms_regs, 8);

    // Write MS1 registers (50–57) for CLK1 (Q channel) — same M value
    si5351_write_regs(i2c, 50, ms_regs, 8);

    // Set CLK0 control register (reg 16)
    // MS0_INT=1 (bit 6), MS_SRC=PLLA (bits 5:4 = 00), CLK_SRC=MS (bits 2:0 = 011)
    // Result: 0b01000011 = 0x43
    si5351_write_reg(i2c, 16, 0x43);

    // Set CLK1 control register (reg 17): same bit pattern as reg 16
    si5351_write_reg(i2c, 17, 0x43);

    // Set CLK1_PHOFF = M in register 166 (90° Q offset)
    // CLK0_PHOFF register 165 stays at 0
    si5351_write_reg(i2c, 166, best_m);

    // PLLA soft reset only — write 0x20 to reg 177 (bit 5 resets PLLA only)
    si5351_write_reg(i2c, 177, 0x20);

    // Enable CLK0 + CLK1 — write reg 3 with bits 0 and 1 cleared
    si5351_write_reg(i2c, 3, 0xFC);  // 0b11111100 clears bits 0 and 1

    return (uint32_t)((uint64_t)xtal * best_n / best_m);
}

// Set CLK2 to freq_hz using PLLB so it is independent of CLK0/CLK1 (PLLA).
// Intended for PCM1808 SCKI: call with 24576000 for 256fs @ 96 kHz (MD0 and MD1 both HIGH on this board).
uint32_t si5351_set_clk2_hz(i2c_inst_t *i2c, uint32_t freq_hz) {
    const uint32_t xtal = 24576000;
    int best_n = 0, best_m = 0;
    uint32_t best_err = UINT32_MAX;

    for (int n = 25; n <= 36; n++) {
        uint32_t vco = xtal * n;
        if (vco < 600000000 || vco > 900000000) continue;
        for (int m = 26; m <= 127; m += 2) {
            uint32_t f = vco / m;
            uint32_t err = (f > freq_hz) ? f - freq_hz : freq_hz - f;
            if (err < best_err) { best_err = err; best_n = n; best_m = m; }
        }
    }
    if (best_n == 0) return 0;

    // Program PLLB (registers 34–41) — same layout as PLLA (26–33)
    uint32_t p1_pll = 128 * best_n - 512;
    uint8_t pll_regs[8] = {
        0x00, 0x01,
        (p1_pll >> 16) & 0x03,
        (p1_pll >> 8)  & 0xFF,
        (p1_pll)       & 0xFF,
        0x00, 0x00, 0x00
    };
    si5351_write_regs(i2c, 34, pll_regs, 8);

    // Program MS2 (registers 58–65)
    uint32_t p1_ms = 128 * best_m - 512;
    uint8_t ms_regs[8] = {
        0x00, 0x01,
        (p1_ms >> 16) & 0x03,
        (p1_ms >> 8)  & 0xFF,
        (p1_ms)       & 0xFF,
        0x00, 0x00, 0x00
    };
    si5351_write_regs(i2c, 58, ms_regs, 8);

    // CLK2 control (reg 18): 0x6F
    // bit7=0 (powered up), bit6=1 (integer), bit5=1 (PLLB), bit4=0 (non-inverted)
    // bits[3:2]=11 (CLK_SRC=MS2), bits[1:0]=11 (8 mA drive)
    si5351_write_reg(i2c, 18, 0x6F);

    // Reset PLLB (bit 7 of reg 177) and wait for lock (LOL_B = reg 0 bit 6)
    si5351_write_reg(i2c, 177, 0x80);
    uint32_t lock_timeout = 100000;
    while (lock_timeout--) {
        if ((si5351_read_reg(i2c, 0) & 0x40) == 0) break;  // LOL_B cleared = locked
    }

    // Enable CLK2: clear bit 2 of register 3 (output enable register)
    uint8_t en = si5351_read_reg(i2c, 3);
    si5351_write_reg(i2c, 3, en & ~0x04);

    return (uint32_t)((uint64_t)xtal * best_n / best_m);
}
