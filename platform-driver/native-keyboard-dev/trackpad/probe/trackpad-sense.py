#!/usr/bin/python3
"""Is the Titan 2 trackpad's sensor alive? Separates a dead analog front end from a pad that senses
but does not report. Needs the pad powered and out of reset, with no kernel driver at the address:
echo 0x20 > /sys/bus/i2c/devices/i2c-N/delete_device leaves GPIO59 and GPIO4 high.

Usage: trackpad-sense.py ADAPTER_NUMBER image
       trackpad-sense.py ADAPTER_NUMBER watch [SECONDS]
       trackpad-sense.py ADAPTER_NUMBER reset

image  Captures one raw image and one delta image through F54. Run it hands off, then again with a
       finger held on the keys, and compare. Writes F54 Data0, the F54 command and the report
       index, as the stock driver's get_report does. No flash and no calibration.
watch  Prints what F01 and F12 report. Writes nothing but the page selector. Reads clear the F01
       interrupt status.
reset  F01 reset command, then the stock configuration: Control28, interrupt enables, configured.

Registers and order come from synaptics_1403_touch.ko. What the images mean is an interpretation,
as no Synaptics document for this chip is at hand:
  command never clears   the scan engine is not running
  raw all equal          no signal from the analog front end: look for a missing rail
  raw alive, delta moves with the finger, watch shows nothing   the report path, not the rail
  raw alive, delta does not move   the sensor does not reach the chip

Stops at the first error other than the stock driver's retried NACK.
"""
import errno
import fcntl
import os
import sys
import time

I2C_SLAVE = 0x0703
PAGE_SELECT = 0xff
CHUNK = 8  # the stock driver splits every read stream into eight-byte receives
NACK_TRIES, NACK_WAIT = 5, 0.02  # pad_i2c_read_data 0xe2e4..0xe4b8
# F54, synaptics_rmi4_f54_get_report_store 0x501c
REPORT_DELTA, REPORT_RAW = 2, 3  # the two types stock reads with no preparation
GET_REPORT = 1
GET_REPORT_POLLS, GET_REPORT_POLL = 50, 0.1  # 0x5304..0x5318
RESET_COMMAND, RESET_WAIT, CRC_POLLS, CRC_POLL = 1, 0.2, 5, 0.02  # query_device 0x11f78..0x120b8
CONTROL28_STOCK = 0xdf


class Pad:
    def __init__(self, bus, address=0x20):
        self.fd = os.open('/dev/i2c-%d' % bus, os.O_RDWR)
        fcntl.ioctl(self.fd, I2C_SLAVE, address)
        self.page = None

    def _nack_retry(self, transfer):
        for attempt in range(NACK_TRIES):
            try:
                return transfer()
            except OSError as error:
                if error.errno != errno.ENXIO or attempt == NACK_TRIES - 1:
                    raise
                time.sleep(NACK_WAIT)
        raise AssertionError

    def _select(self, address):
        page = address >> 8
        if page != self.page:
            self._nack_retry(lambda: os.write(self.fd, bytes((PAGE_SELECT, page))))
            self.page = page

    def read(self, address, count):
        self._select(address)
        self._nack_retry(lambda: os.write(self.fd, bytes((address & 0xff,))))
        data = b''
        while len(data) < count:
            chunk = self._nack_retry(lambda: os.read(self.fd, min(CHUNK, count - len(data))))
            if not chunk:
                raise OSError(errno.EIO, 'short read')
            data += chunk
        return data

    def write(self, address, *values):
        self._select(address)
        self._nack_retry(lambda: os.write(self.fd, bytes((address & 0xff,) + values)))

    def forget_page(self):
        self.page = None


def functions(pad):
    """Every PDT entry by function number: base addresses with the page, and the interrupt mask."""
    found, interrupts = {}, 0
    for page in range(10):
        for index in range(5):
            entry = pad.read((page << 8) | (0xe9 - index * 6), 6)
            if not entry[5]:
                break
            if entry[5] == 0xff:
                sys.exit('PDT reads ff: the pad is not ready')
            count = entry[4] & 7
            found.setdefault(entry[5], {
                'query': (page << 8) | entry[0], 'command': (page << 8) | entry[1],
                'control': (page << 8) | entry[2], 'data': (page << 8) | entry[3],
                'mask': ((1 << count) - 1) << interrupts})
            interrupts += count
    for number in (0x01, 0x12, 0x54):
        if number not in found:
            sys.exit('no F%02x in the PDT: %s' % (number, ' '.join('%02x' % n for n in found)))
    return found


def f12_controls(pad, f12):
    """Addresses of the F12 controls and Data1: a control's offset is the number present before it."""
    size = pad.read(f12['query'] + 4, 1)[0]
    query5 = pad.read(f12['query'] + 5, min(size, 5))
    presence = sum(byte << (8 * i) for i, byte in enumerate(query5[1:]))
    size = pad.read(f12['query'] + 7, 1)[0]
    query8 = pad.read(f12['query'] + 8, min(size, 3))

    def control(number):
        if not (presence >> number) & 1:
            sys.exit('F12 has no control %d' % number)
        return f12['control'] + bin(presence & ((1 << number) - 1)).count('1')

    return control(8), control(28), f12['data'] + (query8[1] & 1)


def show_f01(pad, f01):
    status = pad.read(f01['data'], 2)
    control = pad.read(f01['control'], 2)
    print('F01 status %02x (code %d, unconfigured %d), interrupts %02x; control %02x (sleep mode %d,'
          ' no sleep %d, configured %d), enables %02x' % (
              status[0], status[0] & 0x0f, status[0] >> 7, status[1], control[0], control[0] & 3,
              (control[0] >> 2) & 1, control[0] >> 7, control[1]))


def capture(pad, f54, report, size):
    """One F54 report, or None if the command never clears."""
    pad.write(f54['data'], report)
    pad.write(f54['command'], GET_REPORT)
    started = time.monotonic()
    for _ in range(GET_REPORT_POLLS):
        if not pad.read(f54['command'], 1)[0]:
            break
        time.sleep(GET_REPORT_POLL)
    else:
        return None
    print('  command cleared after %.0f ms' % ((time.monotonic() - started) * 1000))
    pad.write(f54['data'] + 1, 0, 0)
    return pad.read(f54['data'] + 3, size)


def show_image(data, rx, tx, signed):
    values = [int.from_bytes(data[i:i + 2], 'little', signed=signed)
              for i in range(0, len(data), 2)]
    for row in range(tx):
        print('  ' + ' '.join('%6d' % value for value in values[row * rx:(row + 1) * rx]))
    print('  min %d, max %d, %d different values' % (min(values), max(values), len(set(values))))


def image(pad, found):
    control8, _, _ = f12_controls(pad, found[0x12])
    rx, tx = pad.read(control8, 14)[12:14]  # a register packet: one address, read as a stream
    query = pad.read(found[0x54]['query'], 2)
    print('F12 Control8: %d rx, %d tx. F54 query: %d rx, %d tx' % (rx, tx, query[0], query[1]))
    if not rx or not tx or rx * tx * 2 > 128:
        sys.exit('unexpected electrode count: stop')
    show_f01(pad, found[0x01])
    for name, report, signed in (('raw', REPORT_RAW, False), ('delta', REPORT_DELTA, True)):
        print('%s image, report type %d' % (name, report))
        data = capture(pad, found[0x54], report, rx * tx * 2)
        if data is None:
            print('  command did not clear in %.0f s: the scan engine is not running' % (
                GET_REPORT_POLLS * GET_REPORT_POLL))
            break
        show_image(data, rx, tx, signed)
    show_f01(pad, found[0x01])


def watch(pad, found, seconds):
    f01, f12 = found[0x01], found[0x12]
    _, _, data1 = f12_controls(pad, f12)
    print('F12 interrupt mask %02x, Data1 at %03x. Polling %d s' % (f12['mask'], data1, seconds))
    show_f01(pad, f01)
    end = time.monotonic() + seconds
    frames = fingers = 0
    while time.monotonic() < end:
        status = pad.read(f01['data'], 2)
        record = pad.read(data1, 7)
        if status[1] & f12['mask']:
            frames += 1
        if record[0] & 1:
            fingers += 1
            print('finger: status %02x x %d y %d wx %d wy %d' % (
                record[0], record[1] | (record[2] << 8), record[3] | (record[4] << 8),
                record[5], record[6]))
        time.sleep(1 / 30)
    print('%d polls with an F12 interrupt, %d with a finger' % (frames, fingers))
    show_f01(pad, f01)


def reset(pad, found):
    f01, f12 = found[0x01], found[0x12]
    show_f01(pad, f01)
    pad.write(f01['command'], RESET_COMMAND)
    pad.forget_page()
    time.sleep(RESET_WAIT)
    for _ in range(CRC_POLLS):
        status = pad.read(f01['data'], 1)[0]
        if status & 0x0f != 6:
            break
        time.sleep(CRC_POLL)
    else:
        sys.exit('status code stays 6: the configuration check does not end')
    print('after the reset, status %02x' % status)
    _, control28, _ = f12_controls(pad, f12)
    pad.write(control28, CONTROL28_STOCK)
    pad.write(f01['control'] + 1, f01['mask'] | f12['mask'])
    pad.write(f01['control'], pad.read(f01['control'], 1)[0] | 0x80)
    show_f01(pad, f01)


def main():
    arguments = sys.argv[1:]
    if len(arguments) < 2 or arguments[1] not in ('image', 'watch', 'reset'):
        sys.exit(__doc__)
    try:
        pad = Pad(int(arguments[0]))
        found = functions(pad)
        if arguments[1] == 'image':
            image(pad, found)
        elif arguments[1] == 'watch':
            watch(pad, found, int(arguments[2]) if len(arguments) > 2 else 10)
        else:
            reset(pad, found)
        pad.read(0x00, 1)  # leave page 0 selected
    except OSError as error:
        sys.exit('stopped: %s' % error)


if __name__ == '__main__':
    main()
