"""Bounded serial boot-menu candidate. Returns an action; never executes it."""
import os
import select
import time

NATIVE = 'native'
FASTBOOT = 'fastboot'
BANNER = (b'Titan 2 boot: n=Ubuntu (default), f=Fastboot (then yes), r=recovery (not admitted)\n'
          b'Choose within 3 seconds.\n')
HELP = b'Use n, f+yes or r. EOF/timeout selects Ubuntu.\n'
CONFIRM = b'Type yes to enter Fastboot: '
RECOVERY_REFUSED = b'Recovery is not admitted in this candidate; Ubuntu remains available.\n'


def run(read, wait, write, timeout=3.0, monotonic=time.monotonic):
    """Return NATIVE or FASTBOOT after one bounded serial selection.

    read() returns one byte or b'' on EOF. wait(seconds) has select-like semantics.
    There is no implicit action beyond returning a selection.
    """
    if not 0 < timeout <= 10:
        raise ValueError('boot menu timeout must be in (0, 10]')
    write(BANNER)
    deadline = monotonic() + timeout
    confirming = False
    confirmation = bytearray()
    while True:
        remaining = deadline - monotonic()
        if remaining <= 0 or not wait(remaining):
            return NATIVE
        char = read()
        if not char:
            return NATIVE
        if confirming:
            if char in b'\r\n':
                if confirmation == b'yes':
                    return FASTBOOT
                return NATIVE
            confirmation.extend(char)
            if len(confirmation) > 3:
                return NATIVE
            continue
        if char in b'nN\r\n':
            return NATIVE
        if char in b'fF':
            confirming = True
            write(CONFIRM)
        elif char in b'rR':
            write(RECOVERY_REFUSED)
        elif char not in b'\r\n':
            write(HELP)


def serve(fd, timeout=3.0):
    """Run the selector on an already configured serial descriptor."""
    def read():
        return os.read(fd, 1)
    def wait(seconds):
        return bool(select.select([fd], [], [], seconds)[0])
    def write(raw):
        while raw:
            count = os.write(fd, raw)
            if count <= 0:
                raise OSError('short serial write')
            raw = raw[count:]
    return run(read, wait, write, timeout=timeout)
