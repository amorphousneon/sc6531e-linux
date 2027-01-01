#!/usr/bin/env python3
"""Host PC terminal bridge for i2163linux over SC6531E raw bulk USB (1782:4d00).

Usage:
    python3 tools/usb_term.py
Exit:
    Press Ctrl-] (like telnet).
"""
import os, select, sys, termios, time, tty
import usb.core, usb.util

VID, PID = 0x1782, 0x4D00
EP_OUT, EP_IN = 0x02, 0x83

def find_dev():
    while True:
        dev = usb.core.find(idVendor=VID, idProduct=PID)
        if dev is not None:
            try:
                for cfg in dev:
                    for intf in cfg:
                        if dev.is_kernel_driver_active(intf.bInterfaceNumber):
                            dev.detach_kernel_driver(intf.bInterfaceNumber)
            except Exception:
                pass
            try:
                dev.set_configuration()
            except usb.core.USBError as e:
                # Error 16 (EBUSY) is benign if already configured by host/previous run
                if getattr(e, "errno", None) != 16:
                    sys.stderr.write(f"[usb_term: set_configuration warning: {e}]\n")
            return dev
        time.sleep(0.25)

def main():
    fd = sys.stdin.fileno()
    old = termios.tcgetattr(fd)
    sys.stderr.write("i2163linux usb_term: waiting for 1782:4d00 (Ctrl-] to quit)...\n")
    try:
        tty.setraw(fd)
        while True:
            dev = find_dev()
            sys.stderr.write("\r\n[connected to itel it2163]\r\n")
            try:
                while True:
                    # Check PC stdin -> phone EP2 OUT
                    r, _, _ = select.select([fd], [], [], 0.005)
                    if r:
                        data = os.read(fd, 64)
                        if not data:
                            return
                        if b'\x1d' in data:  # Ctrl-]
                            return
                        view = memoryview(data)
                        sent = 0
                        while sent < len(view):
                            n = dev.write(EP_OUT, view[sent:], timeout=500)
                            if not n:
                                break
                            sent += n
                    # Check phone EP3 IN -> PC stdout
                    try:
                        rx = dev.read(EP_IN, 64, timeout=15)
                        if rx:
                            os.write(sys.stdout.fileno(), bytes(rx))
                    except usb.core.USBTimeoutError:
                        pass
            except usb.core.USBError as e:
                sys.stderr.write(f"\r\n[disconnected: {e}; reconnecting...]\r\n")
                time.sleep(0.5)
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, old)
        sys.stderr.write("\n[exited]\n")

if __name__ == '__main__':
    main()
