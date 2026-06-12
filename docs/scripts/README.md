# Python helper scripts — change history

These scripts were written/modified during bring-up. Originals live in `~/Downloads/`;
copies here keep the documentation package self-contained.

---

## `read_serial.py` — read-only serial monitor

**Why it exists:** the guide says to use `screen /dev/tty.usbmodem* 115200`, but on this
macOS machine `screen` fails with **`$TERM too long - sorry`**. This script uses
`pyserial` instead.

**Change log:**
1. Created as a `screen` replacement (pyserial `Serial.readline()` loop).
2. Identified the correct CDC port among 4 enumerated `/dev/tty.usbmodem*` ports
   by probing each — the board is `/dev/tty.usbmodem11201`
   (the exact number can change between reflashes/replugs).
3. **`timeout=1` -> `timeout=None`**: with a 1-second timeout, `readline()` returned
   partial lines and the startup banner was being truncated. `timeout=None` blocks
   until a full line arrives, so the banner prints intact.

**Usage:**
```
python3 read_serial.py
```

---

## `serial_console.py` — two-way serial console

**Why it exists:** `read_serial.py` only reads. Step 8 requires *sending* CDC commands
(`THRESH`, `INTERVAL`) and seeing the board's replies, so this script adds input.

**Design:**
- A background daemon thread runs the read loop (prints `LEVEL` lines continuously).
- The main thread blocks on `input()`; whatever you type is sent with a trailing `\n`.
- **Auto port selection:** picks the first `/dev/tty.usbmodem*` via `glob`, so you don't
  have to hard-code the port number (which changes between reflashes). You can still
  override it: `python3 serial_console.py /dev/tty.usbmodem11201`.
- `timeout=0.1` on the read side keeps the reader responsive without busy-waiting.

**Usage:**
```
python3 serial_console.py            # auto-pick port
python3 serial_console.py <port>     # explicit port
```
Then type e.g. `THRESH,5000000` and watch for `OK THRESH=5000000`.
