#!/usr/bin/env python3
"""Virtual touch panel on /dev/uinput that taps screen points at given times.

usage: sudo uinput_tap.py SEC:X,Y [SEC:X,Y ...]        (480x272 screen coordinates)

Prints the created /dev/input/eventN on its first line and keeps the device alive until
two seconds after the last tap, so bambu-panel can be started with --evdev <node>.
Python 3 stdlib only; needs Linux uinput (modprobe uinput).
"""
import fcntl
import os
import struct
import sys
import time

W, H = 480, 272
EV_SYN, EV_KEY, EV_ABS = 0x00, 0x01, 0x03
ABS_X, ABS_Y, BTN_TOUCH = 0x00, 0x01, 0x14A
ABS_CNT = 0x40
UI_SET_EVBIT, UI_SET_KEYBIT, UI_SET_ABSBIT = 0x40045564, 0x40045565, 0x40045567   # the bit number is passed as the ioctl arg itself
SETUP_SIZE = 80 + 8 + 4 + 4 * 4 * ABS_CNT                                              # struct uinput_user_setup
UI_DEV_SETUP = (1 << 30) | (SETUP_SIZE << 16) | (0x55 << 8) | 99                      # _IOW('U', 99, struct uinput_user_setup)
UI_DEV_CREATE, UI_DEV_DESTROY = 0x5501, 0x5502


def main():
    taps = []
    for arg in sys.argv[1:]:
        sec, xy = arg.split(":")
        x, y = (int(v) for v in xy.split(","))
        taps.append((float(sec), x, y))
    if not taps:
        sys.exit(__doc__)

    fd = os.open("/dev/uinput", os.O_WRONLY | os.O_NONBLOCK)
    for bit in (EV_SYN, EV_KEY, EV_ABS):
        fcntl.ioctl(fd, UI_SET_EVBIT, bit)
    fcntl.ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH)
    for bit in (ABS_X, ABS_Y):
        fcntl.ioctl(fd, UI_SET_ABSBIT, bit)
    absmax = [4095 if i in (ABS_X, ABS_Y) else 0 for i in range(ABS_CNT)]
    zero = struct.pack("%di" % ABS_CNT, *([0] * ABS_CNT))
    # same layout as the legacy struct uinput_user_dev, which we fall back to by write()
    setup = struct.pack("80s4HI", b"bambu-virtual-touch", 0x06, 0x1D6B, 0x0001, 1, 0) + \
        struct.pack("%di" % ABS_CNT, *absmax) + zero + zero + zero
    try:
        fcntl.ioctl(fd, UI_DEV_SETUP, bytearray(setup))   # bytearray: no 1024-byte ioctl limit
    except (ValueError, OSError):
        os.write(fd, setup)
    fcntl.ioctl(fd, UI_DEV_CREATE, 0)

    node = None
    for _ in range(20):
        time.sleep(0.1)
        for name in os.listdir("/sys/class/input"):
            try:
                if open("/sys/class/input/%s/device/name" % name).read().strip() == "bambu-virtual-touch":
                    node = "/dev/input/" + name
            except OSError:
                pass
        if node:
            break
    print(node or "/dev/input/event?", flush=True)
    if not node:
        sys.exit("virtual touch device did not appear")

    def ev(kind, code, value):
        os.write(fd, struct.pack("IIHHi", 0, 0, kind, code, value))

    def tap(x, y):
        ev(EV_KEY, BTN_TOUCH, 1)
        ev(EV_ABS, ABS_X, x * 4096 // W)
        ev(EV_ABS, ABS_Y, y * 4096 // H)
        ev(EV_SYN, 0, 0)
        time.sleep(0.12)
        ev(EV_KEY, BTN_TOUCH, 0)
        ev(EV_SYN, 0, 0)

    start = time.time()
    for sec, x, y in sorted(taps):
        time.sleep(max(0.0, start + sec - time.time()))
        tap(x, y)
    time.sleep(2.0)
    fcntl.ioctl(fd, UI_DEV_DESTROY, 0)
    os.close(fd)


if __name__ == "__main__":
    main()
