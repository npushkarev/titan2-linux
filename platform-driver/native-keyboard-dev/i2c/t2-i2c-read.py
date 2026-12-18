#!/usr/bin/python3
"""One read on a Titan 2 I2C bus. The bus is named by its controller, so a wrong adapter
number cannot send it to the wrong chip, and only the board address listed for that bus is
accepted, so it cannot turn into a scan. It only ever writes the one register byte.

Usage: t2-i2c-read.py [--stop] CONTROLLER ADDR_HEX REG_HEX|- COUNT

The register byte and the read are one combined transfer, or two transfers with a STOP in
between with --stop. REG '-' sends no register byte at all, only a read. COUNT is 1..16, as
longer transfers leave the FIFO path. Needs no i2c-tools."""
import ctypes
import errno
import fcntl
import glob
import os
import sys

I2C_RDWR = 0x0707
I2C_M_RD = 0x0001
ALLOWED = {
    '11e01000.i2c': {0x58},  # I2C6, AW9523 keyboard
    '11d71000.i2c': {0x55},  # I2C11, SH366100 fuel gauge
    '11c22000.i2c': {0x20},  # I2C2, trackpad
    '11c20000.i2c': {0x67},  # I2C0, front touch
}


class Msg(ctypes.Structure):
    _fields_ = [('addr', ctypes.c_uint16), ('flags', ctypes.c_uint16),
                ('len', ctypes.c_uint16), ('buf', ctypes.POINTER(ctypes.c_uint8))]


class Rdwr(ctypes.Structure):
    _fields_ = [('msgs', ctypes.POINTER(Msg)), ('nmsgs', ctypes.c_uint32)]


def transfer(dev, *msgs):
    fcntl.ioctl(dev, I2C_RDWR, Rdwr((Msg * len(msgs))(*msgs), len(msgs)))


args = sys.argv[1:]
stop = args[:1] == ['--stop']
if stop:
    args = args[1:]
if len(args) != 4:
    sys.exit(__doc__)
controller, addr, reg, count = args[0], int(args[1], 16), args[2], int(args[3])
if addr not in ALLOWED.get(controller, ()):
    sys.exit('refused: %02x is not the listed address on %s' % (addr, controller))
if not 1 <= count <= 16:
    sys.exit('refused: count must be 1..16')
if stop and reg == '-':
    sys.exit('refused: --stop needs a register')
adapters = glob.glob('/sys/bus/platform/devices/%s/i2c-*' % controller)
if len(adapters) != 1:
    sys.exit('no adapter on %s: its controller is not bound' % controller)

back = (ctypes.c_uint8 * count)()
read = Msg(addr, I2C_M_RD, count, back)
try:
    with open('/dev/' + os.path.basename(adapters[0]), 'r+b', buffering=0) as dev:
        if reg == '-':
            transfer(dev, read)
        else:
            out = (ctypes.c_uint8 * 1)(int(reg, 16))
            write = Msg(addr, 0, 1, out)
            if stop:
                transfer(dev, write)
                transfer(dev, read)
            else:
                transfer(dev, write, read)
except OSError as error:
    sys.exit('%s: %s' % (errno.errorcode.get(error.errno, error.errno), error.strerror))
print(' '.join('%02x' % byte for byte in back))
