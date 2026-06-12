# Firmware Documentation

**Real-Time Signal Monitor — CPTR 480 Final Project**
**Authors:** Jeffrey Piner & Gavin Isimbi

This document explains the firmware implemented so far for the real-time signal monitor. It is intended as a personal reference — written so the implementation can be picked back up after time away without having to re-derive decisions from the code.

---

## File Overview

| File | Purpose |
|---|---|
| `main.c` | Top-level firmware: hardware init, dual-core setup, DMA pipeline, WS2812, OLED consumer loop |
| `i2s_rx.pio` | PIO program that receives I2S audio from the PCM1808 ADC |
| `ws2812.pio` | PIO program that drives the WS2812 addressable LEDs (copied from Pico SDK) |
| `ssd1306.h/.c` | Minimal SSD1306 OLED driver: init, framebuffer, 8×8 text rendering, I2C flush |

---

## 1. System Architecture

The firmware splits work between two cores:

- **Core 1** owns the DMA pipeline. It never touches USB, I2C, or display hardware. Its only job is to capture audio, copy completed buffers, scan for the peak, and push results to Core 0.
- **Core 0** owns all peripherals: the OLED display, WS2812 LEDs, and CDC serial (to be added). It blocks on the inter-core FIFO waiting for peak results from Core 1.

The two cores communicate through the RP2040's hardware inter-core FIFO. Core 1 fills a static `signal_level_t` struct (containing `peak`, `rms`, and `clips`) and pushes its address as a `uint32_t` into the FIFO. Core 0 pops the pointer, reads the three fields, and drives the outputs. This is a one-way, producer-consumer relationship with no shared state that needs a mutex.

---

## 2. I2S Audio Capture — `i2s_rx.pio` and `i2s_rx_init()`

### What it does

The PCM1808 is the I2S master: it drives BCK (bit clock) and LRCK (word/channel clock). The RP2040 PIO acts as a slave receiver. The PIO program runs on **PIO0** and clocks itself synchronously to the BCK line rather than using an independent clock.

### How the PIO program works

The program loops forever capturing one stereo frame per iteration:

1. **Left channel**: waits for LRCK (GPIO 16) to go LOW, then samples 32 bits from the DATA pin (GPIO 14) on each rising edge of BCK (GPIO 15). After 32 bits it pushes the word to the RX FIFO with `push noblock` — if the FIFO is full, the sample is silently dropped rather than stalling the state machine.
2. **Right channel**: same thing, triggered on LRCK going HIGH.

The shift direction is LEFT so that the MSB (first bit received) ends up at bit 31 after 32 shifts. The PCM1808 sends 24 valid audio bits followed by 8 zero bits, so each word in the FIFO has the sample in `bits[31:8]` and `bits[7:0] = 0x00`.

### Pin assignments

| GPIO | Signal | Direction |
|---|---|---|
| 14 | I2S DATA (DOUT from PCM1808) | Input |
| 15 | I2S BCK | Input |
| 16 | I2S LRCK | Input |
| 10 | PCM1808 FMT | Output — driven LOW for standard I2S 24-bit format |
| 11 | PCM1808 MD1 | Output — driven HIGH for 512fs master mode |

FMT and MD1 are driven before the Si5351a clock is enabled because the PCM1808 latches these mode pins on the first SCKI edge. If they were set after the clock started, the ADC could power up in the wrong format.

### `i2s_rx_init()` — `main.c:70`

Loads the PIO program, sets the IN base to GPIO 14, configures LEFT shift with autopush disabled (the PIO program pushes manually), sets the clock divider to 1.0 (full 125 MHz system clock — gives ~40 cycles per BCK half-period at 3.072 MHz BCK, plenty of margin), and enables the state machine.

---

## 3. DMA Ping-Pong Capture — `dma0_configure()` and `dma0_irq_handler()`

### Why ping-pong

A single DMA channel filling one buffer would have a gap at the end of each fill while the CPU decides where to write next. Ping-pong eliminates that gap: two channels are configured to chain into each other (`ch_a` chains to `ch_b`, `ch_b` chains back to `ch_a`). When one finishes filling its buffer, the other starts automatically with zero CPU involvement. Audio capture is therefore continuous.

### Buffer layout — `main.c:39`

Each buffer holds `WORDS_PER_BUF = 192` 32-bit words: 96 stereo pairs (left/right interleaved), covering 2 ms of audio at 48 kHz. Two buffers (`buf_a` and `buf_b`) alternate in the ping-pong cycle.

### `dma0_configure()` — `main.c:94`

Claims two DMA channels and configures them identically except for their write destination and chain target:
- Read address: the PIO RX FIFO register (fixed, no increment)
- Write address: `buf_a` or `buf_b` (auto-increment through the buffer)
- DREQ: PIO RX DREQ — the DMA only moves a word when the PIO has one ready, keeping the transfer rate locked to the audio sample rate
- `chain_to`: set to the other channel so they hand off automatically

Neither channel is started here. Starting happens in `core1_entry()` so that `DMA_IRQ_0` fires on Core 1's NVIC rather than Core 0's.

### `dma0_irq_handler()` — `main.c:184`

Fires on Core 1 via `DMA_IRQ_0` approximately 500 times per second (once every 2 ms). It does three things:

1. **Identifies which channel just completed** by checking the IRQ status flags for both channels.
2. **Re-arms the completed channel** — restores its write address and transfer count so it is ready when the partner channel finishes and chains back to it. This must happen before the partner finishes, otherwise the chain will re-trigger with stale values.
3. **Kicks off DMA1** — points DMA1's read address at the just-completed buffer and fires it. This immediately frees the ping-pong buffer for the next audio cycle because DMA1 is copying to a separate scratch area.

---

## 4. DMA1 Scratch Copy and Peak Detection — `dma1_configure()` and `dma1_irq_handler()`

### Why a separate scratch buffer

The peak scan loop runs on Core 1 while DMA0 is already filling the next audio buffer. Without a scratch copy, there would be a race condition: DMA0 could start overwriting `buf_a` while Core 1 is still reading it. Copying into `scratch_buf` before the scan starts eliminates this entirely.

### `dma1_configure()` — `main.c:130`

Configures a third DMA channel for memory-to-memory transfer:
- Both read and write addresses increment through their respective buffers
- No DREQ — memory-to-memory transfers run at full bus speed (no peripheral pacing needed)
- Chained to itself (`chain_to = dma1_ch`), which is the SDK idiom for "do not auto-chain anywhere"

The source address is a placeholder at configure time; `dma0_irq_handler()` sets the real source before each trigger.

### `dma1_irq_handler()` — `main.c:153`

Fires on Core 1 via `DMA_IRQ_1` after each scratch copy completes. It:

1. Acknowledges the IRQ.
2. Iterates over all 192 words in `scratch_buf` in a single pass, sign-extending each 24-bit sample by right-shifting the raw 32-bit word by 8 as a signed integer, then computing the absolute value. Each iteration updates the running peak maximum, increments the clip counter if the sample meets or exceeds `clip_threshold`, and accumulates the squared value into a `uint64_t` for RMS.
3. Computes RMS as `sqrtf(sum_sq / WORDS_PER_BUF)` and stores `peak`, `rms`, and `clips` into the static `result` struct.
4. Pushes the address of `result` (cast to `uint32_t`) to Core 0 via `multicore_fifo_push_timeout_us()` with a zero timeout — if the FIFO is full the result is dropped rather than stalling Core 1.

The sign-extension step matters: the PCM1808 delivers samples left-justified in 32-bit words. A sample near negative full scale would be a large unsigned number if read raw. Shifting right by 8 as `int32_t` sign-extends it correctly so the absolute value comparison works.

The full details of the RMS and clips additions are covered in Section 8.

---

## 5. WS2812 LED Brightness — `ws2812.pio`, `ws2812_set_all()`, `ws2812_update_peak()`

### Hardware

GPIO 22 drives a chain of four WS2812 addressable RGB LEDs. WS2812s use a single-wire serial protocol where each bit is encoded as a timed high/low pulse — a 1 is a long high pulse, a 0 is a short one. This cannot be done reliably with GPIO interrupts at 800 kHz, so it requires a PIO state machine.

The WS2812 PIO program is loaded onto **PIO1**, leaving PIO0 free for the I2S receiver. The RP2040 has two independent PIO blocks with four state machines each, so there is no resource conflict.

### `ws2812_program_init()` — called in `main()` at `main.c:327`

This is an inline helper baked into the C SDK block of `ws2812.pio`. It:
- Configures the GPIO as a PIO output
- Sets the shift direction to LEFT with autopush at 24 bits (or 32 for RGBW — we pass `false` for RGB)
- Joins the TX FIFOs for deeper buffering
- Computes the clock divider from `clock_get_hz(clk_sys)` and the desired 800 kHz bit rate — this is why `hardware_clocks` is a link dependency

### `ws2812_set_all()` — `main.c:215`

WS2812 expects color data in GRB order (green first, then red, then blue — not RGB). Each 24-bit GRB value must be left-justified in a 32-bit word because the PIO program shifts out from the MSB. The function builds the word and calls `pio_sm_put_blocking()` four times, once per LED. Because `pio_sm_put_blocking()` waits for TX FIFO space, the four calls execute at the rate the PIO state machine consumes them (~30 µs total for 4 LEDs at 800 kHz).

### `ws2812_update_peak()` — `main.c:225`

Maps a peak value to a color:
- **At or above `clip_threshold`** (runtime-configurable, defaults to ~90% of full scale): all four LEDs turn solid red. This is the clipping indicator.
- **Below threshold**: LEDs glow cyan (equal red=0, green=brightness, blue=brightness) scaled linearly. The brightness byte is computed as `(peak * 255) / clip_threshold`, so silence = off and just-below-clipping = full brightness.

Cyan was chosen over white because it is visually distinct from the red clip indicator and easier to see the brightness gradient on than a single color.

---

## 6. OLED Display — `ssd1306.h/.c`

### Hardware

The SSD1306 is a 128×64 monochrome OLED controller. It sits on the same I2C bus as the Si5351a (GPIO 12 SDA, GPIO 13 SCL, 400 kHz), at address `0x3C`. The firmware talks to both devices on the same bus without any bus arbitration needed because only Core 0 ever issues I2C transactions, and it does so sequentially.

### I2C wire protocol

The SSD1306 distinguishes commands from data using a control byte sent before each payload:
- `0x80` before a command byte — sets Co=1, D/C#=0
- `0x40` before a data stream — sets Co=0, D/C#=1

Commands configure the controller (addressing mode, mux ratio, charge pump, etc.). Data writes go directly into display RAM.

### `ssd1306_init()` — `ssd1306.c:139`

Sends the initialization sequence as a sequence of single-command I2C writes. The command sequence is ported directly from `lab1/ssd1306.py` which was already verified working on the board. Key settings:
- Horizontal addressing mode — makes the framebuffer flush a single sequential write across all pages
- Segment remap and COM scan direction set to match the physical orientation of the display
- Internal charge pump enabled (`0x14`) since no external VCCIO is supplied
- Contrast set to maximum (`0xFF`)

After the command sequence, calls `ssd1306_flush()` to send the zeroed framebuffer to the display, clearing it.

### Framebuffer layout — `ssd1306.c:28`

The internal framebuffer is `uint8_t s_fb[8][128]` — 8 pages of 128 columns. Each byte represents a vertical strip of 8 pixels: bit 0 is the top pixel of that strip, bit 7 is the bottom. This matches the SSD1306's native MONO_VLSB layout. The display is 64 pixels tall, so 8 pages × 8 pixels = 64 pixels of vertical coverage.

### `ssd1306_puts()` — `ssd1306.c:173`

Renders an ASCII string into the framebuffer starting at a given page and column. Each character is looked up in `font8x8`, a 95-entry table of 8-byte column bitmaps covering characters 0x20 (space) through 0x7E (~). The 8 bytes for each character are written sequentially into the framebuffer row. Characters outside that range are silently replaced with a space. Writing stops when the string ends or the right edge of the display is reached.

Nothing appears on screen until `ssd1306_flush()` is called.

### `ssd1306_flush()` — `ssd1306.c:184`

Sets the column and page window to cover the full display (`COL_ADDR 0–127`, `PAGE_ADDR 0–7`), then streams the entire 1024-byte framebuffer over I2C in two transactions: a `nostop` write of the `0x40` data prefix, followed immediately by the framebuffer bytes. The `nostop` flag keeps the bus held between the two writes so the controller sees them as a single continuous data transfer.

### Rate limiting — `main.c:378`

The consumer loop checks `to_ms_since_boot()` and only calls `ssd1306_flush()` if at least 100 ms have elapsed since the last update (~10 Hz). This prevents the I2C bus from being monopolized by OLED writes, which would delay Si5351a transactions and could cause timing issues on the shared bus.

Each update renders four lines:
- Page 0: `"Signal Monitor"` — static title
- Page 2: `"PEAK: XXXXXXX"` — current peak value
- Page 3: `"RMS:  XXXXXXX"` — current RMS value
- Page 5: `"  OK"` or `"CLIP"` — clipping status using the runtime `clip_threshold`

---

## 7. Startup Sequence

The order of initialization in `main()` matters:

1. **USB CDC** — waits for connection before proceeding so early `printf` output isn't dropped.
2. **PCM1808 mode pins (FMT, MD1)** — must be stable before the clock starts.
3. **I2C bus (GPIO 12/13)** — initialized once, shared by Si5351a and OLED.
4. **Si5351a** — provides the 24.576 MHz SCKI clock to the PCM1808. The ADC cannot produce valid audio without it.
5. **OLED** — shows a boot message immediately so there is visual confirmation the display is working before audio starts.
6. **WS2812 (PIO1)** — initialized and cleared before Core 1 launches so the first peak result from the FIFO can be displayed without any setup race.
7. **PIO0 I2S receiver** — starts the state machine.
8. **DMA0 and DMA1** — configured but not started.
9. **Core 1 launch** — Core 1 registers both DMA IRQs on its own NVIC and starts DMA0. From this point the pipeline runs autonomously.
10. **Core 0 consumer loop** — polls CDC for incoming commands, pops results from the inter-core FIFO, and drives the LEDs, OLED, and CDC level reports.

---

## 8. CDC Level Reporting and Command Parsing

### Expanded result struct — `main.c:57`

`signal_level_t` now carries three fields computed per buffer by Core 1:

- `peak` — maximum absolute sample value, same as before
- `rms` — root-mean-square of all samples in the buffer, computed as `sqrt(sum_of_squares / WORDS_PER_BUF)` using `sqrtf` from the C math library. The accumulator is `uint64_t` to avoid overflow: 192 samples × (8,388,607²) fits comfortably within 64 bits.
- `clips` — count of samples whose absolute value meets or exceeds `clip_threshold`. This gives a per-buffer measure of how often the signal is hitting the ceiling, not just whether any single sample did.

Core 1 fills a single static `signal_level_t result` struct and pushes its address (cast to `uint32_t`) into the inter-core FIFO rather than pushing the peak value directly. Core 0 casts the raw FIFO value back to a pointer and reads the three fields. The window for a race between Core 1 overwriting the struct and Core 0 reading it is essentially zero — Core 0 reads three words in nanoseconds, and Core 1 won't touch the struct again for another 2 ms.

### Runtime-configurable threshold and interval — `main.c:32`

`CLIP_THRESHOLD` is no longer a compile-time `#define`. It is now a `volatile uint32_t clip_threshold` that Core 0 can update at runtime via the `THRESH` command. `volatile` is necessary because `dma1_irq_handler` on Core 1 reads it, and without `volatile` the compiler could cache the value in a register and miss updates written by Core 0.

`level_interval_ms` works the same way — it defaults to 500 ms and is updated by the `INTERVAL` command.

Both variables are read by Core 1 (in the ISR) and written by Core 0 (in the command handler). On the RP2040, 32-bit aligned reads and writes are single-bus-cycle atomic operations, so no mutex is needed for these simple word-sized values.

### `dma1_irq_handler` additions — `main.c:153`

The scan loop now accumulates three things in a single pass through `scratch_buf`:
1. Tracks the running maximum for `peak` (same as before)
2. Adds `abs_s * abs_s` to a `uint64_t` accumulator for RMS
3. Increments `clips` whenever `abs_s >= thresh`

Reading `clip_threshold` into a local `thresh` at the top of the handler avoids repeated `volatile` reads inside the loop, which would force a memory access on every iteration.

After the loop, `sqrtf` converts the mean of the squared sum to the RMS value. The result is cast to `uint32_t` since RMS is always positive and within the 24-bit sample range.

### CDC command input — `main.c:353`

The consumer loop uses `getchar_timeout_us(0)` to non-blockingly poll for incoming characters on each iteration. Characters are accumulated into `cmd_buf` until a `\n` or `\r` is received, at which point `parse_command()` is called and the buffer is reset. This is checked on every loop iteration regardless of whether a new peak arrived, so commands are processed promptly even during silence.

### `parse_command()` — `main.c:242`

Uses `sscanf` to match either `THRESH,%lu` or `INTERVAL,%lu`. On a successful match, the corresponding volatile global is updated and a confirmation `OK ...` line is sent back over CDC. Unrecognized input gets an `ERR` response. This follows the same parse-and-respond pattern used for `VER`, `XTAL`, and `FREQ` in the Lab 5 command handler.

### CDC LEVEL reporting — `main.c:392`

Each time a peak result arrives, the loop checks whether `level_interval_ms` milliseconds have elapsed since the last report. If so, it sends:

```
LEVEL,<peak>,<rms>,<clips>
```

The interval check uses the same `now_ms` timestamp already computed for the OLED rate limiter, so no extra `to_ms_since_boot()` call is needed. The default interval is 500 ms, meaning two reports per second at idle. A host can slow this down with `INTERVAL,2000` or speed it up with `INTERVAL,100` depending on how much serial traffic is acceptable.

### Updated OLED display

The display now shows four lines:
- Page 0: `"Signal Monitor"` — static title
- Page 2: `"PEAK: XXXXXXX"` — current peak
- Page 3: `"RMS:  XXXXXXX"` — current RMS
- Page 5: `"  OK"` or `"CLIP"` — clipping status using the runtime threshold

---

## 9. What Is Still TODO

The stretch goals remain: a rolling RMS window across multiple buffers, `GAIN,LOW/OK/CLIP` CDC messages, and an OLED bar graph. The `signal_level_t` struct and the inter-core FIFO pointer mechanism are already set up to carry additional fields without structural changes.
