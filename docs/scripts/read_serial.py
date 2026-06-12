import serial

s = serial.Serial('/dev/tty.usbmodem11201', 115200, timeout=None)
print("Connected. Reset the board now if you want to catch the startup message.")
while True:
    line = s.readline()
    if line:
        print(line.decode('utf-8', errors='replace').rstrip())
