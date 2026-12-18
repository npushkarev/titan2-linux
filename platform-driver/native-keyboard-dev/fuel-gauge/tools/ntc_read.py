#!/usr/bin/python3
"""Read the board thermistors that the stock kernel reads, with no write and no driver.

The stock board_temp.c only reads a data word at these addresses; something else keeps it fresh.
Whether that still runs on the native kernel is what this tool shows: bit 15 says the word is
valid, and a value that moves under load says it is live. Decoding follows board_temp.c, with
the lookup table from the running device tree. Needs /var/tmp/rd32, built from rd32.c.

Usage: ntc_read.py
"""
import struct
import subprocess
import sys

RD32 = '/var/tmp/rd32'
TREE = '/sys/firmware/devicetree/base/'
# Name of the stock thermal zone: device tree node, data word address.
SENSORS = {'ap_ntc': ('thermal-ntc1@1c013128', 0x1c013128),
           'ltepa_ntc': ('thermal-ntc2@1c01312c', 0x1c01312c),
           'nrpa_ntc': ('thermal-ntc3@1c013130', 0x1c013130),
           'tsx_ntc': ('thermal-ntc6@1c013120', 0x1c013120)}
PULLUP_OHM = {0: 100000, 1: 30000, 2: 400000}
PULLUP_V = 184000


def table(node):
    with open(TREE + node + '/temperature-lookup-table', 'rb') as tree:
        raw = tree.read()
    return struct.unpack('>%di' % (len(raw) // 4), raw)


def to_celsius(rows, ohm):
    """Same interpolation as board_ntc_r_to_temp; the table falls with temperature."""
    count = len(rows) // 2
    index = next((i for i in range(count) if ohm >= rows[2 * i + 1]), count)
    if index == 0:
        return rows[0] / 1000
    if index == count:
        return rows[2 * count - 2] / 1000
    high, low = rows[2 * index - 1], rows[2 * index + 1]
    t_high, t_low = rows[2 * index - 2], rows[2 * index]
    return (t_high + (t_low - t_high) * (ohm - high) / (low - high)) / 1000


def decode(word, rows):
    """Return (Celsius or None, note)."""
    if not word & 1 << 15:
        return None, 'not valid'
    selector = word >> 16 & 3
    if selector not in PULLUP_OHM:
        return None, 'bad pull-up selector'
    volts = (word & 0x7fff) * PULLUP_V >> 15
    if volts >= PULLUP_V:
        return None, 'open input'
    return to_celsius(rows, volts * PULLUP_OHM[selector] // (PULLUP_V - volts)), 'valid'


def read_words():
    """Read the data words through rd32: one 32-bit load each, PROT_READ only."""
    output = subprocess.run([RD32] + ['%#x' % address for _, address in SENSORS.values()],
                            check=True, capture_output=True, text=True, timeout=5).stdout
    words = [int(line.split()[1], 16) for line in output.splitlines()]
    return dict(zip(SENSORS, words))


def read_all():
    """Return {zone: (Celsius or None, note, word)}."""
    words = read_words()
    return {zone: decode(words[zone], table(SENSORS[zone][0])) + (words[zone],) for zone in SENSORS}


def main():
    for zone, (celsius, note, word) in read_all().items():
        print('%-10s %08x  %s  %s' % (zone, word, note,
                                      '%.1f C' % celsius if celsius is not None else '-'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
