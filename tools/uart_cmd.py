"""Envoie une commande de maintenance a un Stick par l'UART de logs.

Usage : python tools/uart_cmd.py COM9 D
D = mode flashage, R = redemarrage, T = fichier d'essai + evenement MTP.
"""
import sys
import time

import serial

ser = serial.Serial()
ser.port = sys.argv[1]
ser.baudrate = 921600
ser.timeout = 0.2
ser.dtr = False
ser.rts = False
ser.open()
ser.write(sys.argv[2].encode())
ser.flush()
end = time.time() + (float(sys.argv[3]) if len(sys.argv) > 3 else 1.5)
buf = b""
while time.time() < end:
    buf += ser.read(4096)
ser.close()
sys.stdout.buffer.write(buf.replace(b"\r\n", b"\n"))
