#!/usr/bin/env python3
"""Two-way serial console for the Final Project board.
Reads LEVEL lines in the background and lets you type CDC commands
(THRESH,<n> / INTERVAL,<n>) and see the board's replies.

Usage:  python3 serial_console.py [port]
If no port is given it auto-picks the first /dev/tty.usbmodem* it finds.
"""
import sys
import glob
import threading
import serial

def pick_port():
    if len(sys.argv) > 1:
        return sys.argv[1]
    ports = sorted(glob.glob('/dev/tty.usbmodem*'))
    if not ports:
        sys.exit("No /dev/tty.usbmodem* port found. Is the board plugged in?")
    return ports[0]

port = pick_port()
s = serial.Serial(port, 115200, timeout=0.1)
print(f"Connected to {port}.")
print("Type a command and press Enter, e.g.:")
print("    THRESH,5000000")
print("    INTERVAL,1000")
print("Ctrl-C to quit.\n")

def reader():
    while True:
        line = s.readline()
        if line:
            print(line.decode('utf-8', errors='replace').rstrip())

t = threading.Thread(target=reader, daemon=True)
t.start()

try:
    while True:
        cmd = input()
        s.write((cmd.strip() + "\n").encode('utf-8'))
except (KeyboardInterrupt, EOFError):
    print("\nClosing.")
    s.close()
