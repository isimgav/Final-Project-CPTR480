# Final Project — Real-Time Signal Monitor
## Consolidated Documentation

**Course:** CPTR480
**Team:** Jeffrey Piner & Gavin Isimbi
**Board:** WWU 2026 SDR board (Raspberry Pi Pico / RP2040)
**Firmware:** `final_project.uf2`

---

## 1. What the project does

A real-time audio signal monitor. Audio enters through the ADC IN jack, is digitized
by a PCM1808 stereo ADC, captured by the Pico over I2S, and analyzed live. The board
reports peak / RMS / clip levels three ways:

- **USB serial** — `LEVEL,<peak>,<rms>,<clips>` lines
- **SSD1306 OLED** — live `PEAK:` / `RMS:` readout with `OK` / `CLIP` status
- **WS2812 LEDs** — cyan (scaled by level), solid red when clipping

**Signal pipeline:**
`Si5351a/CMOS osc (24.576 MHz SCKI) -> PCM1808 ADC -> I2S -> PIO -> DMA ping-pong -> Core 1 compute -> Core 0 report`

---

## 2. Hardware connections (GPIO map)

| GPIO | Signal              | Direction (Pico) |
|------|---------------------|------------------|
| 14   | I2S DATA (DOUT)     | input            |
| 15   | I2S BCK             | input            |
| 16   | I2S LRCK / WS       | input            |
| 10   | FMT                 | output (=0)      |
| 11   | MD1                 | output           |
| 12   | I2C SDA (OLED + Si5351a) | bidir       |
| 13   | I2C SCL             | output           |
| 22   | WS2812 data         | output           |

> **Note on LRCK:** the step-by-step guide lists GPIO 7, but the working firmware and
> board use **GPIO 16**. The PCM1808 is the **I2S master** (it generates BCK and LRCK
> from SCKI), so the Pico reads DATA / BCK / LRCK all as **inputs**.

---

## 3. Hardware verification (from the firmware startup banner)

```
Final Project — Real-Time Signal Monitor
FMT (GPIO 10) = 0  [PCM1808 Master 256fs / 96 kHz]
```

This confirms:
- PCM1808 running in **Master mode, 256fs, 96 kHz**
- SCKI (24.576 MHz) is reaching the ADC
- BCK = SCKI / 4 = **6.144 MHz** (measured on logic analyzer, matches 256fs master)

---

## 4. Schematic / PCB analysis (via kicad-happy)

The KiCad project was reviewed with **kicad-happy** (AI design-review tool). Key findings:

### 4.1 SCKI clock path — required a manual fix
- **JP5** is an *open-by-default* solder jumper that gates the CMOS oscillator's
  24.576 MHz output to the PCM1808 SCKI pin. **It had to be physically bridged**
  (soldered) for the ADC to receive a clock. Before bridging: "waiting for audio".
- Schematic label typo: the PCM1808 sheet pin is named **`SKCI`** while the oscillator
  sheet pin is **`SCKI`** (letters transposed). KiCad still nets them together, and the
  PCB is routed correctly, but the label mismatch is a latent bug.

### 4.2 PCM1808 mode pins (confirmed on the PCB)
- **MD0 (pin 10) -> tied directly to +3.3V** (HIGH)
- **MD1 (pin 11) -> `/MD1` net**, driven by the Pico (GPIO 11)
- With MD0 high, the device runs as I2S master; firmware reports 256fs / 96 kHz.

### 4.3 Analog input front-end (traced from the ADC IN jack)
```
J1 Tip  (T) -> C4 (1uF) -> R3 (430R) -> VINR (pin 14)   [right channel]
J1 Ring (R) -> C3 (1uF) -> R2 (430R) -> VINL (pin 13)   [left channel]
J1 Sleeve(S) -> ground
C6 / C7 (2.2nF) from VINL / VINR to GND   = anti-alias / filter caps
```
- The **1uF series caps (C3/C4) AC-couple the input** -> the generator's DC offset is
  blocked, so generator offset must be left at **0 V**.
- JP18 / JP19 are *open* solder jumpers that would instead route the internal SDR
  I/Q signals into the ADC; leaving them open is correct when using the external jack.

---

## 5. Debugging journey & fixes

| # | Symptom | Root cause | Fix |
|---|---------|-----------|-----|
| 1 | "waiting for audio" | SCKI not reaching PCM1808 (JP5 open) | Bridged JP5 |
| 2 | `screen` failed: `$TERM too long` | macOS quirk | Wrote `read_serial.py` (pyserial) |
| 3 | Startup banner truncated | `timeout=1` cut `readline()` | Changed to `timeout=None` |
| 4 | Peak pinned at full scale, ~90 clips, **no response to amplitude** | Only ONE channel driven; firmware scans **both** L+R and takes the max, so the **floating channel railed on noise** and set the peak | Drive **both** tip + ring with the signal (ground to sleeve) |
| 5 | Peak frozen at exactly `0x3FFFFF` | I2S word-boundary artifact sets a half-scale noise floor | Cosmetic; documented (not fixed) |
| 6 | Slow swell into the rail (intermittent clips) | Input amplitude modulation — generator modulation mode and/or intermittent ground | Disabled AM/sweep, reseated ground, lowered amplitude |

### Key insight (fix #4)
The firmware's analysis loop scans **every word** in the buffer (both interleaved L and R
channels) and reports the **maximum**:
```c
for (int i = 0; i < WORDS_PER_BUF; i++) {        // L and R interleaved -- BOTH scanned
    int32_t s = (int32_t)scratch_buf[i] >> 8;    // 24-bit signed, sign-extended
    if (abs_s > peak) peak = abs_s;              // peak = max over L *and* R
}
```
So any **un-driven channel floats and rails on noise**, pinning the peak regardless of
the channel you are actually driving. Driving both channels (or grounding the unused
one) is mandatory for a meaningful reading.

---

## 6. Signal levels reference

24-bit signed samples; full scale = `0x7FFFFF` = **8,388,607**.

| Value | Count | Meaning |
|-------|-------|---------|
| Full scale | 8,388,607 | absolute ceiling |
| Clip threshold (default) | 7,549,741 | ~90% FS; firmware flags CLIP above this |
| `0x3FFFFF` | 4,194,303 | I2S artifact noise floor (peak can't read below this) |
| **Target clean signal** | peak ~5-6M, clips 0 | RMS ≈ peak × 0.707 for a pure sine |

Captured runs are in [`logs/`](logs/):
- `01_clipping_2vpp.txt` — overdriven, peak railed
- `02_floating_channel_pinned.txt` — both channels tied but peak stuck at 0x3FFFFF
- `03_beat_modulation_500mvpp.txt` — peak tracking, slow swell into rail
- `04_clean_stable.txt` — flat, stable, clips = 0 (demo quality)

---

## 7. Python helper scripts

Both live in [`scripts/`](scripts/). See [`scripts/README.md`](scripts/README.md)
for the change history.

### `read_serial.py` — read-only monitor
Replaces `screen` (which fails on macOS with `$TERM too long`). Opens the CDC port and
prints every line. Uses `timeout=None` so the startup banner is not truncated.

### `serial_console.py` — two-way console
Streams `LEVEL` lines in a background thread **and** lets you type CDC commands. Auto-
selects the first `/dev/tty.usbmodem*` port. Used for Step 8 (THRESH / INTERVAL).

---

## 8. CDC runtime commands (Step 8)

Sent via `serial_console.py`:

| Command | Board reply | Effect |
|---------|-------------|--------|
| `THRESH,5000000` | `OK THRESH=5000000` | lower clip threshold (forces CLIP on a normal signal — good for demoing red LEDs) |
| `INTERVAL,1000` | `OK INTERVAL=1000` | change LEVEL print interval to 1000 ms |

Reset to defaults by resending original values or reflashing
(`THRESH,7549741`, `INTERVAL,500`).

---

## 9. Status checklist (step-by-step guide)

- [x] Step 1-3 — firmware built & flashed
- [x] Step 4 — serial terminal working
- [x] Step 5 — OLED verified (shows live PEAK / RMS)
- [x] Step 6 — WS2812 LEDs respond (cyan/white on audio, red on clip)
- [x] Step 7 — audio data verified (`LEVEL` lines, clips = 0 on clean signal)
- [ ] Step 8 — CDC commands (run `serial_console.py`, capture replies)
- [ ] Step 9 — `python3 Labs/test_lab7.py` (only Part 1 applies)
- [ ] Step 10 — **documentation**: photos of OLED + LEDs, captured LEVEL log

---

## 10. Remaining to-do (for the graded deliverable)

1. **Photos** — add the images listed in [`screenshots/README.md`](screenshots/README.md).
   The OLED + LED photos are the "main deliverable for the hardware portion."
2. **CDC commands** — run `serial_console.py`, demo `THRESH` / `INTERVAL`, screenshot the replies.
3. **Capture a clean log:**
   ```
   python3 ~/Downloads/read_serial.py | tee ~/Downloads/final_project_docs/logs/final_capture.txt
   ```
   Run ~10 s on a clips=0 signal, then Ctrl-C.

---

## 11. Generator settings that produced a clean signal

- Waveform: **Sine**, 1 kHz
- Amplitude: **~400-500 mVpp** (drop until clips = 0 with headroom)
- DC offset: **0 V** (input is AC-coupled, offset is blocked anyway)
- Modulation: **AM / sweep / burst all OFF**
- Connection: signal -> **both Tip and Ring**, ground -> **Sleeve**
