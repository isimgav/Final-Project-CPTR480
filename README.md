# Real-Time Signal Monitor

Plug in an audio signal and this board tells you how strong it is, live. It shows the
level on a small screen, on four LEDs, and over USB. If the signal gets too loud, the
LEDs turn red.

Jeffrey Piner and I (Gavin Isimbi) built it for our CPTR 480 final project at Walla
Walla University in Spring 2026. It runs on the WWU 2026 SDR board, which uses an
RP2040 (the Raspberry Pi Pico chip). We wrote the firmware in C.

## What you see

| Output | What it shows |
|--------|---------------|
| **Screen (OLED)** | Peak level, average level (RMS), and `OK` or `CLIP` |
| **LEDs** | Cyan that gets brighter with the signal, solid red when it is too loud |
| **USB** | A line like `LEVEL,5507473,4718324,0` twice a second: peak, RMS, and how many samples were too loud |

## How it works

```
audio jack -> ADC -> PIO -> DMA -> Core 1 (measures) -> Core 0 (shows the result)
```

The audio never stops coming in: 96,000 samples a second for each channel, 24 bits
each. The hard part is keeping up without missing any, so we split the work between
the two cores:

- **Core 1 only captures and measures.** The DMA fills one buffer while the other one
  is being used, then they swap (ping-pong). That way there is no gap in the audio.
  Core 1 goes through each buffer and finds the peak, the RMS, and the samples that
  are too loud.
- **Core 0 does everything else.** It runs the screen, the LEDs and the USB. If the
  screen is slow, the audio doesn't have to wait for it.

Each buffer holds about 1 ms of audio.

## What we ran into

- **It was stuck on "waiting for audio."** The clock wasn't reaching the ADC because a
  solder jumper on the board (JP5) is open by default. We had to bridge it.
- **The guide had the wrong pin.** It listed one of the audio signals (LRCK) on GPIO 7,
  but the board wires it to GPIO 16.
- **The level was stuck at the maximum.** We were only driving one of the two stereo
  channels. The other one was floating and picking up noise, and our code reports the
  louder of the two. This one cost us a while to figure out. The fix was to feed the
  signal into both channels.
- **One we didn't fix:** when the signal is quiet, the peak doesn't read below
  4,194,303, which is half of full scale. We only trust the readings above that.

## Try it

You need the [Pico SDK](https://github.com/raspberrypi/pico-sdk), with `PICO_SDK_PATH`
set to where it is.

```sh
mkdir build && cd build
cmake ..
cmake --build .
```

Hold BOOTSEL while you plug in the board, then copy `final_project.uf2` onto the
`RPI-RP2` drive that shows up.

To test it, connect a signal generator to the ADC IN jack:

- 1 kHz sine wave, 400 to 500 mVpp, 0 V offset, modulation off
- Signal on **both** the tip and the ring, ground on the sleeve

To read the USB output, run `python3 docs/scripts/serial_console.py` (it needs
`pyserial`). You can also type two commands:

| Command | What it does |
|---------|--------------|
| `THRESH,<value>` | Changes the level that counts as too loud |
| `INTERVAL,<ms>` | Changes how often the `LEVEL` lines are sent |

## Files

| File | What it is |
|------|------------|
| `main.c` | The main firmware: both cores, the DMA, and the outputs |
| `i2s_rx.pio` | Reads the audio from the ADC |
| `ws2812.pio` | Drives the LEDs |
| `ssd1306.c`, `si5351.c` | Drivers for the screen and the clock chip |
| [`FIRMWARE.md`](FIRMWARE.md) | A longer explanation of the firmware |
| [`docs/`](docs/README.md) | Pin map, recorded test results, debugging notes and scripts |
| `Real-Time_Signal_Monitor.pptx` | Our final presentation |
