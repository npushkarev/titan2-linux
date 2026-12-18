#!/usr/bin/python3
"""Run a CPU load on chosen cores while watching the battery gauge. Stop it on any limit.

The kernel has no thermal support and no cpufreq. titan2-thermald guards the chip from user space
when it runs. This tool's own protection is stopping the load, and the gauge sees the battery, not
the chip: it lags. Keep tests short and watch the trend.
A failed or implausible reading stops the load. Nothing is written to any device.

Usage: load_test.py --cpus 4 [--seconds 60] [--max-temp 42] [--max-rise 3] [--min-volt 3500]
                    [--max-current 4000] [--max-ntc 60] [--baseline 20] [--cooldown 60]
Exit status: 0 ran to the end, 1 stopped on a limit, 2 refused to start.
"""
import argparse
import ctypes
import hashlib
import mmap
import os
import signal
import struct
import sys
import time

import gauge_read

try:
    import ntc_read
except ImportError:
    ntc_read = None

PERF_EVENT_OPEN = 241
PR_SET_PDEATHSIG = 1
BLOCK = bytes(1 << 20)
libc = ctypes.CDLL(None, use_errno=True)
libc.syscall.restype = ctypes.c_long


def online(cpu):
    if cpu == 0:
        return True
    try:
        with open('/sys/devices/system/cpu/cpu%d/online' % cpu) as state:
            return state.read().strip() == '1'
    except OSError:
        return False


def open_cycles(cpu):
    """A CPU cycle counter on one core. Busy cycles per second are its clock. None if refused."""
    attr = bytearray(128)  # PERF_ATTR_SIZE_VER7; PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES
    struct.pack_into('<IIQ', attr, 0, 0, len(attr), 0)
    buffer = (ctypes.c_char * len(attr)).from_buffer(attr)
    fd = libc.syscall(ctypes.c_long(PERF_EVENT_OPEN), buffer, ctypes.c_long(-1), ctypes.c_long(cpu),
                      ctypes.c_long(-1), ctypes.c_long(0))
    return fd if fd >= 0 else None


def cycles(fd):
    return int.from_bytes(os.read(fd, 8), 'little') if fd is not None else 0


def start_worker(cpu, shared, slot):
    pid = os.fork()
    if pid:
        return pid
    try:
        libc.prctl(PR_SET_PDEATHSIG, signal.SIGKILL)
        os.sched_setaffinity(0, {cpu})
        count = ctypes.c_uint64.from_buffer(shared, slot * 8)
        while True:
            hashlib.sha256(BLOCK).digest()
            count.value += 1
    finally:
        os._exit(1)


class Test:
    def __init__(self, args, dev):
        self.args, self.dev = args, dev
        self.log = open(args.log, 'a', buffering=1)
        self.ntc_live = ntc_read is not None and os.path.exists(ntc_read.RD32)
        self.start = time.monotonic()

    def say(self, line):
        print(line, flush=True)
        self.log.write(line + '\n')

    def sample(self):
        """Return (gauge values, Celsius of the AP thermistor or None)."""
        values, _, odd = gauge_read.read_all(self.dev)
        if odd:
            raise ValueError('implausible ' + ', '.join(odd))
        board = None
        if self.ntc_live:
            try:
                board = ntc_read.read_all()['ap_ntc'][0]
            except (OSError, ValueError, IndexError, KeyError, ArithmeticError,
                    ntc_read.subprocess.SubprocessError):
                self.ntc_live = False
        return values, board

    def row(self, phase, values, board, extra=''):
        self.say('%4d %-8s %4d mV %+5d mA %5.1f C chip %5.1f C %3d %%%s%s' % (
            time.monotonic() - self.start, phase, values['voltage_mv'], values['current_ma'],
            values['temp_c'], values['chip_temp_c'], values['charge_pct'],
            ' board %5.1f C' % board if board is not None else '', extra))

    def limit(self, values, board, base_temp):
        args = self.args
        if values['temp_c'] >= args.max_temp:
            return 'battery %.1f C reached %.1f C' % (values['temp_c'], args.max_temp)
        if values['temp_c'] - base_temp >= args.max_rise:
            return 'battery rose %.1f C from %.1f C' % (values['temp_c'] - base_temp, base_temp)
        if values['voltage_mv'] <= args.min_volt:
            return 'battery %d mV reached %d mV' % (values['voltage_mv'], args.min_volt)
        if abs(values['current_ma']) >= args.max_current:
            return 'battery current %d mA' % values['current_ma']
        if board is not None and board >= args.max_ntc:
            return 'board %.1f C reached %.1f C' % (board, args.max_ntc)
        return None


def run(args, dev):
    test = Test(args, dev)
    test.say('--- %s cpus %s seconds %d limits battery %.1f C, rise %.1f C, %d mV, %d mA, board %.1f C' % (
        time.strftime('%F %T'), args.cpus, args.seconds, args.max_temp, args.max_rise, args.min_volt,
        args.max_current, args.max_ntc))
    idle = []
    try:
        values, board = test.sample()
        test.row('start', values, board)
        if values['temp_c'] > args.max_temp - 2 or values['voltage_mv'] < args.min_volt + 100:
            test.say('refused: battery is already near a limit')
            return 2
        end = time.monotonic() + args.baseline
        while time.monotonic() < end:
            time.sleep(args.interval)
            values, board = test.sample()
            idle.append(values['current_ma'])
            test.row('idle', values, board)
    except (OSError, ValueError) as error:
        test.say('refused: gauge read failed: %s' % error)
        return 2
    base_temp, base_current = values['temp_c'], sum(idle) / max(len(idle), 1)
    counters = {cpu: open_cycles(cpu) for cpu in args.cpus}
    shared = mmap.mmap(-1, 8 * len(args.cpus))
    workers = [start_worker(cpu, shared, slot) for slot, cpu in enumerate(args.cpus)]
    status, reason, loaded = 0, None, []
    try:
        begin = last = time.monotonic()
        blocks = [0] * len(args.cpus)
        busy = [cycles(counters[cpu]) for cpu in args.cpus]
        while time.monotonic() - begin < args.seconds:
            time.sleep(args.interval)
            now = time.monotonic()
            extra = ''
            for slot, cpu in enumerate(args.cpus):
                count = struct.unpack_from('<Q', shared, slot * 8)[0]
                ticks = cycles(counters[cpu])
                megahertz = (ticks - busy[slot]) / (now - last) / 1e6
                extra += ' | cpu%d %.0f MB/s %s' % (
                    cpu, (count - blocks[slot]) / (now - last),
                    '%.0f MHz' % megahertz if counters[cpu] is not None else 'clock n/a')
                blocks[slot], busy[slot] = count, ticks
            last = now
            if any(os.waitpid(pid, os.WNOHANG)[0] for pid in workers):
                reason = 'a load process ended'
                break
            values, board = test.sample()
            loaded.append(values['current_ma'])
            test.row('load', values, board, extra)
            reason = test.limit(values, board, base_temp)
            if reason:
                break
    except (OSError, ValueError) as error:
        reason = 'gauge read failed: %s' % error
    finally:
        for pid in workers:
            try:
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
            except (ProcessLookupError, ChildProcessError):
                pass
    if reason:
        test.say('STOPPED: ' + reason)
        status = 1
    if loaded:
        average = sum(loaded) / len(loaded)
        test.say('current idle %+.0f mA, under load %+.0f mA, so the load costs about %.0f mA at the battery' % (
            base_current, average, abs(base_current - average)))
    end = time.monotonic() + args.cooldown
    while time.monotonic() < end:
        time.sleep(args.interval)
        try:
            values, board = test.sample()
        except (OSError, ValueError) as error:
            test.say('gauge read failed: %s' % error)
            status = 1
            break
        test.row('cool', values, board)
    return status


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--cpus', required=True, help='comma list, such as 0 or 4,5')
    parser.add_argument('--seconds', type=int, default=60, help='load time, at most 600')
    parser.add_argument('--max-temp', type=float, default=42, help='stop at this battery C')
    parser.add_argument('--max-rise', type=float, default=3, help='stop at this battery rise in C')
    parser.add_argument('--min-volt', type=int, default=3500, help='stop at this battery mV')
    parser.add_argument('--max-current', type=int, default=4000, help='stop at this discharge mA')
    parser.add_argument('--max-ntc', type=float, default=60, help='stop at this AP thermistor C')
    parser.add_argument('--baseline', type=int, default=20, help='idle seconds first')
    parser.add_argument('--cooldown', type=int, default=60, help='idle seconds after')
    parser.add_argument('--interval', type=int, default=5, help='seconds between samples')
    parser.add_argument('--log', default='/var/tmp/titan2-load-test.log')
    args = parser.parse_args()
    args.cpus = [int(cpu) for cpu in args.cpus.split(',')]
    if not 0 < args.seconds <= 600 or not all(0 <= cpu <= 7 and online(cpu) for cpu in args.cpus):
        print('refused: seconds must be 1..600 and every chosen CPU must be online')
        return 2
    # The parent also stops the load if it is told to end, for example by a lost SSH session.
    for signum in (signal.SIGHUP, signal.SIGTERM, signal.SIGINT):
        signal.signal(signum, lambda number, frame: sys.exit(1))
    with gauge_read.open_bus() as dev:
        return run(args, dev)


if __name__ == '__main__':
    sys.exit(main())
