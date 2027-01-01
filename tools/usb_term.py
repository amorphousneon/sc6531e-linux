#!/usr/bin/env python3
"""Host PC terminal bridge for i2163linux over SC6531E raw bulk USB (1782:4d00).

Usage:
    python3 tools/usb_term.py
Exit:
    Press Ctrl-] (like telnet).
"""
import os, select, sys, termios, tty
import usb.core, usb.util

VID, PID = 0x1782, 0x4D00
EP_OUT, EP_IN = 0x02, 0x83

def write_all(out_fd, data):
    view = memoryview(data)
    written = 0
    while written < len(view):
        n = os.write(out_fd, view[written:])
        if n <= 0:
            break
        written += n

def poll_exit(fd, timeout):
    r, _, _ = select.select([fd], [], [], timeout)
    if r:
        data = os.read(fd, 64)
        if not data or b'\x1d' in data or b'\x03' in data:
            return True
    return False

def find_dev(fd):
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
                    sys.stderr.write(f"[usb_term: set_configuration warning: {e}]\r\n")
            return dev
        if poll_exit(fd, 0.25):
            return None

def main():
    fd = sys.stdin.fileno()
    out_fd = sys.stdout.fileno()
    old = termios.tcgetattr(fd)
    sys.stderr.write("i2163linux usb_term: waiting for 1782:4d00 (Ctrl-] to quit)...\n")
    try:
        tty.setraw(fd)
        while True:
            dev = find_dev(fd)
            if dev is None:
                return
            sys.stderr.write("\r\n[connected to itel it2163]\r\n")
            rx_active = False
            try:
                while True:
                    # Check PC stdin -> phone EP2 OUT
                    r, _, _ = select.select([fd], [], [], 0.0 if rx_active else 0.005)
                    if r:
                        data = os.read(fd, 64)
                        if not data or b'\x1d' in data:  # EOF or Ctrl-]
                            return
                        view = memoryview(data)
                        sent = 0
                        timeouts = 0
                        while sent < len(view):
                            try:
                                n = dev.write(EP_OUT, view[sent:], timeout=500)
                            except usb.core.USBTimeoutError:
                                timeouts += 1
                                if timeouts >= 5:
                                    raise
                                continue
                            if not n:
                                break
                            timeouts = 0
                            sent += n
                    # Drain phone EP3 IN -> PC stdout (bounded burst)
                    packets = 0
                    for i in range(16):
                        try:
                            rx = dev.read(EP_IN, 64, timeout=15 if i == 0 else 1)
                        except usb.core.USBTimeoutError:
                            break
                        if not rx:
                            break
                        write_all(out_fd, bytes(rx))
                        packets += 1
                    rx_active = (packets == 16)
            except usb.core.USBError as e:
                sys.stderr.write(f"\r\n[disconnected: {e}; reconnecting...]\r\n")
            finally:
                try:
                    usb.util.dispose_resources(dev)
                except Exception:
                    pass
            if poll_exit(fd, 0.5):
                return
    except KeyboardInterrupt:
        pass
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, old)
        sys.stderr.write("\n[exited]\n")

if __name__ == '__main__':
    main()
