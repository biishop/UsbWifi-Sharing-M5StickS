"""Lit les logs d'un Stick sur un port serie pendant N secondes.

Usage : python tools/read_log.py COM11 [secondes] [--reset]
--reset redemarre l'ESP32 (ligne RTS) avant la lecture, pour voir les logs de demarrage.
"""
import sys
import time

import serial

port = sys.argv[1]
seconds = float(sys.argv[2]) if len(sys.argv) > 2 and not sys.argv[2].startswith("-") else 5.0
reset = "--reset" in sys.argv

def open_port():
    s = serial.Serial()
    s.port = port
    s.baudrate = 921600
    s.timeout = 0.05
    s.dtr = False
    s.rts = False
    s.open()
    return s


ser = open_port()
if reset:
    ser.rts = True
    time.sleep(0.2)
    ser.rts = False
    # Le port USB-Serial-JTAG est re-enumere par le reset : on le rouvre des que possible.
    try:
        ser.close()
    except Exception:
        pass
    deadline = time.time() + 5
    while True:
        try:
            ser = open_port()
            break
        except serial.SerialException:
            if time.time() > deadline:
                raise
            time.sleep(0.02)
end = time.time() + seconds
buf = b""
while time.time() < end:
    try:
        buf += ser.read(4096)
    except serial.SerialException:
        # Sur l'USB-Serial-JTAG, le port disparait un instant pendant le reset.
        try:
            ser.close()
        except Exception:
            pass
        while time.time() < end:
            try:
                ser = open_port()
                break
            except serial.SerialException:
                time.sleep(0.02)
try:
    ser.close()
except Exception:
    pass
sys.stdout.buffer.write(buf.replace(b"\r\n", b"\n"))
