# Real-Time Signal Monitor

CPTR 480 final project. Jeffrey Piner and Gavin Isimbi.

This is firmware for the WWU 2026 SDR board (a YD-RP2040 Pico clone) that listens to whatever is plugged into the ADC IN jack and tells you how strong the signal is, live. It reads the audio off the PCM1808 over I2S, scans every buffer for peak, RMS, and clipping, and shows the result three ways at once: as text over USB serial, on the SSD1306 OLED, and on the four WS2812 LEDs.

We built it on top of the audio pipeline from Labs 4–7, so the capture path is the same DMA setup we already had. The new part is the analysis and the three outputs.

## What it does

When audio is coming in, the board reports the level three ways:

- **USB serial** — prints `LEVEL,<peak>,<rms>,<clips>` lines over USB CDC, twice a second by default.
- **OLED** — shows `PEAK:` and `RMS:` with an `OK` / `CLIP` status line, refreshed about ten times a second.
- **LEDs** — the four LEDs glow cyan scaled by how strong the signal is, and go solid red the moment it clips.

The signal path is:

```
Si5351a / CMOS osc (24.576 MHz SCKI) -> PCM1808 ADC -> I2S -> PIO -> DMA ping-pong -> Core 1 compute -> Core 0 report
```

## Hardware connections

The PCM1808 is the I2S master, so it generates BCK and LRCK from SCKI and the Pico reads DATA, BCK, and LRCK all as inputs. The only lines the Pico drives toward the ADC are FMT and MD1, plus the shared I2C bus and the WS2812 data line.

| GPIO | Signal | Direction (Pico) |
|------|--------|------------------|
| 14 | I2S DATA (DOUT) | input |
| 15 | I2S BCK | input |
| 16 | I2S LRCK / WS | input |
| 10 | FMT | output (= 0) |
| 11 | MD1 | output |
| 12 | I2C SDA (OLED + Si5351a) | bidir |
| 13 | I2C SCL | output |
| 22 | WS2812 data | output |

At boot the firmware prints `FMT (GPIO 10) = 0 -> PCM1808 Master 256fs / 96 kHz`. With MD0 tied high on the board, the ADC runs as the I2S master at 256fs, which puts BCK at SCKI / 4 = 6.144 MHz (we confirmed that on the logic analyzer).

## How it's built

Two cores, and they don't fight over anything.

**Core 1** owns the DMA pipeline and never touches USB, I2C, or the display. PIO0 captures the I2S stream and DMA0 ping-pongs it into two buffers. When a buffer fills, a second DMA channel copies it to a scratch area so the capture buffers can keep refilling without a read/write race. Then Core 1 makes one pass over the scratch buffer: it sign-extends each 24-bit sample, tracks the largest one (peak), sums the squares (RMS), and counts how many samples are over the clip threshold.

**Core 0** owns every peripheral and blocks on the inter-core FIFO waiting for results. It drives the OLED, maps the peak to an LED color, prints the `LEVEL` lines, and parses the runtime commands.

The two cores talk over the RP2040 hardware FIFO, which only moves 32-bit words. So Core 1 fills a static result struct and pushes its address; Core 0 pops the pointer and reads the three values out. Nothing is shared and written at the same time, so there's no lock.

Each buffer is 192 words (96 stereo pairs, about 2 ms of audio), and the DMA interrupt fires roughly 500 times a second.

## Building and flashing

You need the Pico SDK set up (`PICO_SDK_PATH` pointing at your pico-sdk clone). This repo builds on its own:

```
mkdir build && cd build
cmake ..
cmake --build .
```

That produces `final_project.uf2`. To flash it, hold BOOTSEL while plugging in the board so it shows up as the `RPI-RP2` drive, then copy the UF2 onto it:

```
cp final_project.uf2 /Volumes/RPI-RP2/
```

The board reboots into the firmware on its own. If the copy ends with an "Input/output error", that's usually fine — the board reset and unmounted the drive partway through the copy, which is expected.

## Using it

Feed a signal into the ADC IN jack. A function generator set to a 1 kHz sine works well for testing. A couple of things to know:

- The input is AC-coupled through 1 µF caps, so any DC offset on the generator is blocked. Leave the offset at 0 V.
- The firmware scans **both** stereo channels and reports the larger one, so drive **both** the tip and the ring of the jack (ground to the sleeve). If you leave one channel open it floats, picks up noise, and rails — which pins the peak and lights the LEDs red even with a clean signal on the other channel. This one cost us a while to figure out.
- Keep the amplitude modest (around 400–500 mVpp is a good clean starting point) and turn off any AM/sweep/burst modulation on the generator.

To read the serial output on macOS, `screen` did not work for us (it kept failing with `$TERM too long`), so there are two small pyserial scripts in `docs/scripts/`: `read_serial.py` just prints the stream, and `serial_console.py` also lets you type commands back.

Two commands are supported at runtime over CDC:

| Command | Reply | Effect |
|---------|-------|--------|
| `THRESH,<value>` | `OK THRESH=<value>` | moves the clip threshold (lower it to force a CLIP / red on a normal signal for a demo) |
| `INTERVAL,<ms>` | `OK INTERVAL=<ms>` | changes how often the LEVEL lines are sent |

Both revert to their defaults on reset.

## What the numbers mean

Samples are 24-bit signed, so full scale is 0x7FFFFF = 8,388,607.

| Marker | Value | Note |
|--------|-------|------|
| Full scale | 8,388,607 | the absolute ceiling; a floating or railed input sits here |
| Clip threshold (default) | 7,549,741 | about 90% of full scale; over this the status goes to CLIP and the LEDs go red |
| I2S noise floor | 4,194,303 | an artifact of the I2S word boundary; the peak can't read below this |
| Clean signal | peak ~5–6 M, clips 0 | what a good 1 kHz sine looks like; RMS is roughly peak × 0.707 |

A clean capture looks like this, flat and stable with no clips:

```
LEVEL,5507473,4718324,0
LEVEL,5529512,4646823,0
LEVEL,5367852,4567810,0
LEVEL,5518756,4600974,0
```

## Bring-up notes

A few things that bit us, in case they help later:

- **"waiting for audio" at startup** — the SCKI clock wasn't reaching the PCM1808. JP5 is an open-by-default solder jumper that gates the oscillator's clock to the ADC, and it has to be bridged.
- **LRCK pin** — the step-by-step guide listed LRCK on GPIO 7, but the board actually wires it to GPIO 16. The firmware reads it on 16.
- **`screen` on macOS** — wouldn't open the CDC port (`$TERM too long`), so we use the pyserial scripts instead.
- **Floating channel railing** — see the note under "Using it." Driving only one channel makes the other float and rail, which pins the peak.

## Files

| File | What it is |
|------|------------|
| `main.c` | the firmware — dual-core setup, DMA, analysis, OLED/LED/CDC output, command parser |
| `i2s_rx.pio` | PIO I2S receiver (slave to the PCM1808's clocks) |
| `ws2812.pio` | PIO program that drives the WS2812 LED chain |
| `ssd1306.c` / `ssd1306.h` | minimal SSD1306 OLED driver over I2C |
| `si5351.c` / `si5351.h` | Si5351a clock generator driver (from our Lab 3) |
| `CMakeLists.txt` | build setup |
| `pico_sdk_import.cmake` | standard Pico SDK bootstrap |
| `FIRMWARE.md` | longer write-up of the firmware internals |
| `Real-Time_Signal_Monitor.pptx` | the final presentation slides |

More documentation, captured logs, and the helper scripts are in `docs/`.
