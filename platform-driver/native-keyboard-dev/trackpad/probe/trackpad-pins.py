#!/usr/bin/python3
"""Read only: what state did the boot chain leave the Titan 2 trackpad in?

It reads debugfs and sysfs. It writes nothing, requests no GPIO and sends nothing on any bus.
With --gates it also reads three clock status registers through /dev/mem; the third, 11c25e00,
has never been read on a native kernel, so it is opt-in.

Pin line format, drivers/pinctrl/mediatek/pinctrl-paris.c, mtk_pctrl_show_one_pin:
  pin 59 (GPIO59) 59:pinctrl_paris 059: M D O I DD S E P U [(r1 r0) or (rsel)]
  mode, direction (1 output), output latch, input level, drive, schmitt, input enable,
  pull enable, pull up; the digits are printed without spaces.
"""
import ctypes
import glob
import os
from pathlib import Path
import re
import sys

PINCTRL = '/sys/kernel/debug/pinctrl/*pinctrl_paris*'
WATCH = (
    (4, 'trackpad reset, stock output high = run'),
    (59, 'trackpad rail enable, stock output high, never low'),
    (75, 'trackpad attention, stock input, low = pending'),
    (129, 'I2C2 SCL, expect mode 1'),
    (130, 'I2C2 SDA, expect mode 1'),
    (13, 'rear touch interrupt, do not touch'),
    (31, 'rear touch reset, do not touch'),
    (30, 'rear panel reset, do not touch'),
    (6, 'front touch reset, panel tp-rst-gpios, do not touch'),
    (53, 'keyboard reset, for comparison: driven high by the driver'),
    (12, 'keyboard interrupt, for comparison'),
)
NODE = Path('/sys/firmware/devicetree/base/soc/i2c@11c22000/cap_tkpd@2a')
GPIO_CELLS = {'cap_tkpd_mtk,rst-gpio': 4, 'touch_pad,pwr-gpio': 59, 'touch_pad,irq-gpio': 75}
PIN_RE = re.compile(r'\d{3}: (\d)(\d)(\d)(\d)(\d\d)(\d)(\d)(\d)(\d)')


def text(path):
    try:
        return Path(path).read_text(errors='replace')
    except OSError as error:
        return 'unreadable: %s\n' % error


def pin_fields(line):
    match = PIN_RE.search(line)
    return match and dict(zip(('mode', 'dir', 'out', 'in', 'drive', 'smt', 'ies', 'pull', 'up'),
                              (int(group) for group in match.groups())))


def show_pins():
    roots = glob.glob(PINCTRL)
    if len(roots) != 1:
        print('pinctrl debugfs directory not found:', roots)
        return {}
    root = roots[0]
    print('==', root)
    lines = {}
    for line in text(root + '/pins').splitlines():
        match = re.match(r'pin (\d+) ', line)
        if match:
            lines[int(match.group(1))] = line
    states = {}
    for pin, role in WATCH:
        line = lines.get(pin, 'absent')
        states[pin] = pin_fields(line)
        print('%3d  %-52s %s' % (pin, role, line))
        print('     %s' % states[pin])
    print('== pinmux-pins')
    names = set(pin for pin, _ in WATCH)
    for line in text(root + '/pinmux-pins').splitlines():
        match = re.match(r'pin (\d+) ', line)
        if match and int(match.group(1)) in names:
            print(line)
    return states


def show_verdict(states):
    print('== reading')
    power, reset, attention = states.get(59), states.get(4), states.get(75)
    scl, sda = states.get(129), states.get(130)
    if power:
        driven = power['mode'] == 0 and power['dir'] == 1 and power['out'] == 1
        print('GPIO59 %s' % ('is driven high: the rail enable is on' if driven else
                             'is not driven high: the pad is probably unpowered, drive it high'))
    if reset:
        driven = reset['mode'] == 0 and reset['dir'] == 1 and reset['out'] == 1
        print('GPIO4  %s' % ('is driven high: out of reset' if driven else
                             'is not driven high: the pad is held or floating, run the stock sequence'))
    if attention:
        print('GPIO75 mode %d, %s, reads %d' % (attention['mode'],
              'output' if attention['dir'] else 'input', attention['in']))
    if scl and sda:
        print('I2C2 pads mode %d/%d, SCL reads %d, SDA reads %d' % (
            scl['mode'], sda['mode'], scl['in'], sda['in']))
        if scl['mode'] != 1 or sda['mode'] != 1:
            print('  NOT muxed to I2C: stop, the controller cannot reach the bus')
        elif not (scl['in'] and sda['in']):
            print('  a line reads low. If GPIO59 is not high yet, the pull-up rail may hang on it: '
                  'run trackpad-rmi.py --power, then read this again. If it stays low, something '
                  'holds the bus: stop')
        else:
            print('  both high: idle bus with powered pull-ups')


def show_tree():
    print('== device tree, running kernel')
    if not NODE.is_dir():
        print('node absent:', NODE)
        return
    print('reg', (NODE / 'reg').read_bytes().hex())
    for name, pin in GPIO_CELLS.items():
        raw = (NODE / name).read_bytes()
        cells = [int.from_bytes(raw[i:i + 4], 'big') for i in range(0, len(raw), 4)]
        print('%s cells %s, expected pin %d: %s' % (
            name, cells, pin, 'ok' if len(cells) == 3 and cells[1] == pin and not cells[2] else 'DIFFERENT'))


def show_controller():
    print('== controller')
    device = Path('/sys/bus/platform/devices/11c22000.i2c')
    bank = Path('/sys/bus/platform/devices/11c25000.syscon')
    for label, path in (('controller', device), ('clock bank', bank)):
        if not path.exists():
            print(label, 'absent:', path)
            continue
        driver = path / 'driver'
        print(label, path.name, 'driver', os.path.basename(os.readlink(driver)) if driver.exists() else None,
              'override', text(path / 'driver_override').strip())
    if device.exists():
        print('suppliers', sorted(p.name for p in device.iterdir() if p.name.startswith('supplier:')))
        print('adapters', sorted(p.name for p in device.iterdir() if p.name.startswith('i2c-')))
    print('== input devices')
    print(' '.join(re.findall(r'^N: Name="(.*)"$', text('/proc/bus/input/devices'), re.M)))
    print('== modules')
    print(' '.join(line.split()[0] for line in text('/proc/modules').splitlines()))


def read_words(addresses):
    """One aligned 32-bit load each, through a mapping of /dev/mem. Python's own mmap copies
    bytes, a poor fit for device memory."""
    libc = ctypes.CDLL(None, use_errno=True)
    libc.mmap.restype = ctypes.c_void_p
    libc.mmap.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int,
                          ctypes.c_int, ctypes.c_long)
    fd = os.open('/dev/mem', os.O_RDONLY | os.O_SYNC)
    try:
        for address in addresses:
            base = libc.mmap(None, 4096, 1, 1, fd, address & ~0xfff)  # PROT_READ, MAP_SHARED
            if base in (None, ctypes.c_void_p(-1).value):
                raise OSError(ctypes.get_errno(), 'mmap %x' % address)
            yield ctypes.c_uint32.from_address(base + (address & 0xfff)).value
    finally:
        os.close(fd)


def show_gates():
    print('== clock gates, bit set = gated')
    top, perao = read_words((0x10000090, 0x11036010))
    print('TOP_CFG8 10000090 = %08x, selector %d, gate bit %d' % (top, (top >> 16) & 3, (top >> 23) & 1))
    print('PERAO   11036010 = %08x, DMA gate bit 29 = %d' % (perao, (perao >> 29) & 1))
    if (top >> 16) & 3 != 2 or (top >> 23) & 1 or (perao >> 29) & 1:
        print('I2C clock or APDMA gate is not as the I2C6 driver found it: not reading the next bank')
        return
    east = next(read_words((0x11c25e00,)))
    print('EAST    11c25e00 = %08x, I2C2 gate bit 2 = %d' % (east, (east >> 2) & 1))
    print('I2C2 clock', 'closed' if (east >> 2) & 1 else 'open')


def main():
    if os.geteuid():
        sys.exit('needs root for debugfs')
    show_tree()
    show_verdict(show_pins())
    show_controller()
    if '--gates' in sys.argv[1:]:
        show_gates()


if __name__ == '__main__':
    main()
