#!/usr/bin/python3
"""Read the Titan 2 trackpad's register map over a bound I2C2 adapter.

Usage: trackpad-rmi.py ADAPTER_NUMBER [--power] [--addr 2c]

No RMI register is written. What goes on the wire to the pad: the page selector (register 0xff,
which only moves the pad's page latch), the offset byte of each read, and the reads themselves.
Reading F01 data clears the pad's pending interrupt bits. The address is 0x20, or 0x2c, the one
other address the stock driver tries: this is not a scan and touches nobody else on the bus.

--power drives GPIO59 and GPIO4 first, in the order and with the delays of the stock driver's
probe. GPIO59 only ever goes high; the stock driver never lowers it. The levels stay after this
program exits, as they do after the stock driver's gpio_free.

Stops at the first error and does not retry.
"""
import errno
import fcntl
import os
import struct
import sys
import time

I2C_SLAVE = 0x0703
GPIO_V2_GET_LINE = (3 << 30) | (592 << 16) | (0xB4 << 8) | 0x07
GPIO_V2_SET_VALUES = (3 << 30) | (16 << 16) | (0xB4 << 8) | 0x0F
GPIO_V2_FLAG_OUTPUT = 1 << 3
GPIO_V2_ATTR_OUTPUT_VALUES = 2
RESET, RAIL = 4, 59
MEANING = {
    errno.ENXIO: 'no acknowledge: nothing answers at this address',
    errno.ETIMEDOUT: 'timeout: SCL held low or the controller is stuck. Stop here',
    errno.EAGAIN: 'arbitration lost: SDA held low by something on the bus. Stop here',
    errno.EOPNOTSUPP: 'the adapter refused this transfer shape',
    errno.EBUSY: 'a kernel driver is bound at this address',
}


def hold_output(chip, line, value):
    offsets = struct.pack('<I', line) + bytes(63 * 4)
    consumer = b'titan2-trackpad'.ljust(32, b'\0')
    attr = struct.pack('<IIQQ', GPIO_V2_ATTR_OUTPUT_VALUES, 0, value, 1) + bytes(9 * 24)
    config = struct.pack('<QI', GPIO_V2_FLAG_OUTPUT, 1) + bytes(20) + attr
    request = bytearray(offsets + consumer + config + struct.pack('<II', 1, 0) + bytes(20) +
                        struct.pack('<i', -1))
    assert len(request) == 592
    fcntl.ioctl(chip, GPIO_V2_GET_LINE, request)
    return struct.unpack_from('<i', request, 588)[0]


def set_output(line_fd, value):
    fcntl.ioctl(line_fd, GPIO_V2_SET_VALUES, bytearray(struct.pack('<QQ', value, 1)))


def stock_power_sequence():
    """synaptics_rmi4_probe 0xfba4..0xfe1c, delays from the __const_udelay calls."""
    chip = os.open('/dev/gpiochip0', os.O_RDWR)
    reset = hold_output(chip, RESET, 1)
    hold_output(chip, RAIL, 1)
    time.sleep(0.220)
    set_output(reset, 0)
    time.sleep(0.020)
    set_output(reset, 1)
    time.sleep(0.120)
    print('GPIO59 high, GPIO4 pulsed low for 20 ms, 120 ms settled')
    # The line file descriptors stay open until this program exits, which holds the lines.


class Pad:
    def __init__(self, bus, address):
        self.fd = os.open('/dev/i2c-%d' % bus, os.O_RDWR)
        fcntl.ioctl(self.fd, I2C_SLAVE, address)
        self.page = None

    def read(self, address, count):
        page, offset = address >> 8, address & 0xff
        if page != self.page:
            os.write(self.fd, bytes((0xff, page)))
            self.page = page
        os.write(self.fd, bytes((offset,)))
        data = b''
        while len(data) < count:  # eight-byte receives, as the stock driver does
            chunk = os.read(self.fd, min(8, count - len(data)))
            if not chunk:
                raise OSError(errno.EIO, 'short read')
            data += chunk
        return data


def bits(presence):
    return sum(presence[i] << (8 * i) for i in range(len(presence)))


def popcount_below(value, position):
    return bin(value & ((1 << position) - 1)).count('1')


def dump(pad):
    print('== page description table')
    functions, interrupts = {}, 0
    for page in range(10):
        for index in range(5):
            entry = pad.read((page << 8) | (0xe9 - index * 6), 6)
            if not entry[5]:
                break
            print('page %d F%02x query %02x command %02x control %02x data %02x interrupts %d version %d raw %s' % (
                page, entry[5], entry[0], entry[1], entry[2], entry[3], entry[4] & 7, (entry[4] >> 5) & 3, entry.hex()))
            if entry[5] == 0xff:
                print('  0xff is no function: the pad is not ready or this is not an RMI device')
                return
            mask = ((1 << (entry[4] & 7)) - 1) << interrupts
            interrupts += entry[4] & 7
            functions.setdefault(entry[5], (page, entry, mask))
    irq_bytes = (interrupts + 7) // 8
    print('interrupt sources %d, %d status bytes' % (interrupts, irq_bytes))
    if 0x01 not in functions or 0x12 not in functions:
        print('no F01 or no F12: the module will refuse this pad. Functions:',
              ' '.join('%02x' % number for number in functions))
        return
    page, entry, mask = functions[0x01]
    base = page << 8
    query = pad.read(base | entry[0], 21)
    status = pad.read(base | entry[3], 1 + irq_bytes)
    control = pad.read(base | entry[2], 1 + irq_bytes)
    print('== F01, interrupt mask %#x' % mask)
    print('query %s' % query.hex())
    print('manufacturer %d (1 = Synaptics), product %r' % (query[0], bytes(query[11:21])))
    print('status %s: code %d, flash programming %d, unconfigured %d, interrupts %s' % (
        status[:1].hex(), status[0] & 0x0f, (status[0] >> 6) & 1, status[0] >> 7, status[1:].hex()))
    print('control %s: sleep mode %d, no sleep %d, configured %d, enables %s' % (
        control[:1].hex(), control[0] & 3, (control[0] >> 2) & 1, control[0] >> 7, control[1:].hex()))
    page, entry, mask = functions[0x12]
    base = page << 8
    query_base, control_base = base | entry[0], base | entry[2]
    print('== F12, interrupt mask %#x' % mask)
    print('query0 %s (bit 0: register descriptors, what upstream rmi_f12 requires)' % pad.read(query_base, 1).hex())
    size = pad.read(query_base + 4, 1)[0]
    query5 = pad.read(query_base + 5, min(size, 5)) if size else b''
    print('query4 size %d, query5 %s' % (size, query5.hex()))
    presence = bits(query5[1:])
    size = pad.read(query_base + 7, 1)[0]
    query8 = pad.read(query_base + 8, min(size, 3)) if size else b''
    print('query7 size %d, query8 %s' % (size, query8.hex()))
    missing = [number for number in (8, 23, 28) if not (presence >> number) & 1]
    if missing:
        print('controls %s are not present: the module will refuse this pad' % missing)
        return
    control8 = pad.read(control_base + popcount_below(presence, 8), 14)
    control23 = pad.read(control_base + popcount_below(presence, 23), 2)
    control28 = pad.read(control_base + popcount_below(presence, 28), 1)
    print('control8 %s: max x %d, max y %d (stock hardcodes 1440, 720)' % (
        control8.hex(), control8[0] | (control8[1] << 8), control8[2] | (control8[3] << 8)))
    print('control23 %s: object classes %#x, maximum objects %d' % (control23.hex(), control23[0], control23[1]))
    print('control28 %s (stock writes df)' % control28.hex())
    if len(query8) > 1:
        print('data0 present %d, data1 present %d, Data1 at %#x' % (
            query8[1] & 1, (query8[1] >> 1) & 1, (base | entry[3]) + (query8[1] & 1)))


def main():
    arguments = sys.argv[1:]
    power = '--power' in arguments
    if power:
        arguments.remove('--power')
    address = 0x20
    if '--addr' in arguments:
        index = arguments.index('--addr')
        address = int(arguments[index + 1], 16)
        del arguments[index:index + 2]
    if len(arguments) != 1 or address not in (0x20, 0x2c):
        sys.exit(__doc__)
    try:
        if power:
            stock_power_sequence()
        print('adapter %s address %#x' % (arguments[0], address))
        dump(Pad(int(arguments[0]), address))
        print('done, no RMI register written')
    except OSError as error:
        sys.exit('stopped: %s (%s)' % (error, MEANING.get(error.errno, 'unexpected')))


if __name__ == '__main__':
    main()
