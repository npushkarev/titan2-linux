#!/usr/bin/python3
"""Print battery voltage, current, temperature and charge from the Titan 2 SH366100 gauge.

Read-only. Each value is one combined I2C transfer from the fixed list below: the register
byte, a repeated start, two bytes back. This is the wire sequence of the stock fauge.ko read
path. There is no write path: manufacturer access (register 0x3e, then 0x40) and the stock
module's flash and profile writes are never used.

Usage: gauge_read.py [--watch SECONDS] [--raw]
Exit status: 0 good, 1 bus error, 2 a value outside its plausible range.
"""
import argparse
import ctypes
import fcntl
import glob
import os
import sys
import time

I2C_RDWR = 0x0707
I2C_M_RD = 0x0001
BUS = '/sys/bus/platform/devices/11d71000.i2c'
ADDRESS = 0x55


class Msg(ctypes.Structure):
    _fields_ = [('addr', ctypes.c_uint16), ('flags', ctypes.c_uint16),
                ('len', ctypes.c_uint16), ('buf', ctypes.POINTER(ctypes.c_uint8))]


class Rdwr(ctypes.Structure):
    _fields_ = [('msgs', ctypes.POINTER(Msg)), ('nmsgs', ctypes.c_uint32)]


def signed16(word):
    return word - 65536 if word >= 32768 else word


def celsius(word):
    return (signed16(word) - 2731) / 10


# Commands and decoding from the stock fauge.ko, fg_monitor_workfunc and fg_read_soc. The
# ranges only flag a misread; they are not battery limits.
REGISTERS = {
    'voltage_mv': (0x08, lambda word: word, 2500, 4700),
    'current_ma': (0x0c, signed16, -10000, 10000),
    'temp_c': (0x06, celsius, -30, 90),
    'charge_pct': (0x2c, lambda word: word, 0, 100),
    'average_ma': (0x14, signed16, -10000, 10000),
    'chip_temp_c': (0x28, celsius, -30, 90),
    'remaining_mah': (0x10, signed16, 0, 10000),
    'full_mah': (0x12, signed16, 0, 10000),
}


def open_bus():
    """Open the I2C11 adapter, found by its controller and never by a number."""
    names = glob.glob(BUS + '/i2c-*')
    if len(names) != 1:
        raise SystemExit('no I2C11 adapter under %s: run i2c-up 11 first' % BUS)
    return open('/dev/' + os.path.basename(names[0]), 'r+b', buffering=0)


def read_word(dev, register):
    out = (ctypes.c_uint8 * 1)(register)
    back = (ctypes.c_uint8 * 2)()
    msgs = (Msg * 2)(Msg(ADDRESS, 0, 1, out), Msg(ADDRESS, I2C_M_RD, 2, back))
    fcntl.ioctl(dev, I2C_RDWR, Rdwr(msgs, 2))
    return back[0] | back[1] << 8


def read_all(dev):
    """Return (values, raw words, names of implausible values). OSError on a bus error."""
    values, raw, odd = {}, {}, []
    for name, (register, decode, low, high) in REGISTERS.items():
        raw[name] = read_word(dev, register)
        values[name] = decode(raw[name])
        if not low <= values[name] <= high:
            odd.append(name)
    return values, raw, odd


def direction(current_ma):
    # Stock consumers treat a positive value as current into the battery. Confirm it once
    # on the phone by plugging and unplugging the cable.
    if current_ma > 0:
        return 'into battery'
    return 'out of battery' if current_ma < 0 else 'none'


def show(values, raw, odd, want_raw):
    line = ('%s  %d mV  %+d mA %s  %.1f C  %d %%  |  average %+d mA  gauge chip %.1f C  '
            '%d of %d mAh' % (time.strftime('%H:%M:%S'), values['voltage_mv'],
                              values['current_ma'], direction(values['current_ma']),
                              values['temp_c'], values['charge_pct'], values['average_ma'],
                              values['chip_temp_c'], values['remaining_mah'],
                              values['full_mah']))
    if want_raw:
        line += '  |  ' + ' '.join('%02x=%04x' % (REGISTERS[name][0], word)
                                   for name, word in raw.items())
    print(line, flush=True)
    if odd:
        print('CHECK implausible: ' + ', '.join(odd), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--watch', type=float, metavar='SECONDS', help='repeat until stopped')
    parser.add_argument('--raw', action='store_true', help='also print the raw words')
    args = parser.parse_args()
    status = 0
    with open_bus() as dev:
        while True:
            try:
                values, raw, odd = read_all(dev)
            except OSError as error:
                print('%s  bus error: %s' % (time.strftime('%H:%M:%S'), error), flush=True)
                status = 1
            else:
                show(values, raw, odd, args.raw)
                status = 2 if odd else 0
            if not args.watch:
                return status
            time.sleep(args.watch)


if __name__ == '__main__':
    sys.exit(main())
