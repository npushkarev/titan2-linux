"""Fast single-process PID1 storage and rootfs handoff for Titan 2 (R89).

Replaces the 44-second R53 research audit harness on normal boot while keeping
every hardware safety boundary intact:
- verifies exact kernel release (R89), reviewed device serial, empty modprobe,
  clean taint baseline (0 or 4096), and SHA-256 of all 10 storage modules from
  held file descriptors before finit_module(2);
- protects all 80 UFS block devices RO=1 immediately after discovery (NVRAM,
  Android userdata, and boot partitions stay RO=1 throughout Linux uptime);
- handles confirmed split-disk and Android slot-switch requests before mount;
- verifies primary+backup GPT CRCs and ext4 superblock; replays a dirty journal
  via e2fsck -p -E journal_only only when needed;
- unprotects only sdc + sdc75, mounts directly RW, verifies root inode and
  retained SSH bundle, prepares /run runtime units, restores full 8-core CPU
  affinity, and switch_roots directly to systemd;
- fails closed into the USB serial rescue shell on any unexpected condition.
"""
import array
import ctypes
import errno
import fcntl
import hashlib
import json
import os
import re
import signal
import stat
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

SYS_FINIT_MODULE = 273
BLKROSET = 0x125d
BLKROGET = 0x125e
BLKFLSBUF = 0x1261

EXPECTED_BLOCK_COUNT = 80
ALLOWED_PRELOADED = frozenset((
    'titan2_i2c_dev',
    'titan2_touch_rail',
    'rmi_core',
    'titan2_rmi_i2c',
    'titan2_lk_kms',
))
E2FSCK_PIN = {
    'bytes': 413720,
    'sha256': 'e08e5d3c172369356a92c5f20f28260bba5b7ae35726144e5bdf83383dee026a',
}


def _kmsg(text):
    try:
        with open('/dev/kmsg', 'w', encoding='utf-8') as stream:
            stream.write(f'<6>TITAN2_BOOT {text[:220]}\n')
    except OSError:
        pass


def _prefer_big_cores():
    try:
        os.sched_setaffinity(0, {4, 5, 6, 7})
    except (AttributeError, OSError):
        pass


def _restore_all_cores():
    try:
        os.sched_setaffinity(0, set(range(os.cpu_count() or 8)))
    except (AttributeError, OSError):
        pass


def _write_sysfs(path, text):
    fd = os.open(str(path), os.O_WRONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        raw = text.encode('ascii')
        if os.write(fd, raw) != len(raw):
            raise OSError(errno.EIO, f'short sysfs write: {path}')
    finally:
        os.close(fd)


def _wait_for(predicate, label, timeout=10.0, interval=0.01):
    deadline = time.monotonic() + timeout
    while True:
        value = predicate()
        if value:
            return value
        if time.monotonic() >= deadline:
            raise TimeoutError(f'timed out waiting for {label}')
        time.sleep(interval)


def _loaded_modules(proc_modules='/proc/modules'):
    names = set()
    with open(proc_modules, 'r', encoding='ascii') as stream:
        for line in stream:
            parts = line.split()
            if parts:
                names.add(parts[0])
    return names


def _finit_module(fd, libc=None):
    if libc is None:
        libc = ctypes.CDLL(None, use_errno=True)
        libc.syscall.restype = ctypes.c_long
    ctypes.set_errno(0)
    rc = libc.syscall(ctypes.c_long(SYS_FINIT_MODULE), ctypes.c_int(fd), ctypes.c_char_p(b''), ctypes.c_int(0))
    err = ctypes.get_errno() if rc != 0 else 0
    return rc, err


def load_verified_module(path, expected_pin, libc=None):
    """Open module with O_NOFOLLOW, verify exact byte count and SHA-256 from held FD, then finit_module."""
    fd = os.open(str(path), os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_size != expected_pin['bytes']:
            raise ValueError(f'module size mismatch: {path}')
        digest = hashlib.sha256()
        remaining = st.st_size
        while remaining > 0:
            chunk = os.read(fd, min(262144, remaining))
            if not chunk:
                raise ValueError(f'short module read: {path}')
            digest.update(chunk)
            remaining -= len(chunk)
        if digest.hexdigest() != expected_pin['sha256']:
            raise ValueError(f'module sha256 mismatch: {path}')
        os.lseek(fd, 0, os.SEEK_SET)
        rc, err = _finit_module(fd, libc=libc)
        if rc != 0 and err != errno.EEXIST:
            raise OSError(err, f'finit_module({path}) failed: errno={err}')
    finally:
        os.close(fd)


def _verify_file_pin(path, expected_pin):
    fd = os.open(str(path), os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_size != expected_pin['bytes']:
            raise ValueError(f'tool size mismatch: {path}')
        digest = hashlib.sha256()
        total = 0
        while True:
            chunk = os.read(fd, 262144)
            if not chunk:
                break
            digest.update(chunk)
            total += len(chunk)
        if total != expected_pin['bytes'] or digest.hexdigest() != expected_pin['sha256']:
            raise ValueError(f'tool sha256 mismatch: {path}')
    finally:
        os.close(fd)


def set_block_ro(dev_path, value):
    fd = os.open(str(dev_path), os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        fcntl.ioctl(fd, BLKROSET, array.array('i', [1 if value else 0]), True)
        readback = array.array('i', [0 if value else 1])
        fcntl.ioctl(fd, BLKROGET, readback, True)
        if readback[0] != (1 if value else 0):
            raise OSError(errno.EIO, f'BLKROSET readback mismatch on {dev_path}')
    finally:
        os.close(fd)


def scan_block_inventory(sys_block=Path('/sys/class/block'), dev_root=Path('/dev')):
    rows = []
    for node in sorted(sys_block.iterdir(), key=lambda entry: entry.name):
        if not re.fullmatch(r'sd[a-z]+(?:[0-9]+)?', node.name):
            continue
        try:
            dev_node = dev_root / node.name
            if not stat.S_ISBLK(os.lstat(dev_node).st_mode):
                return None
            real = node.resolve()
            is_part = (node / 'partition').exists()
            parent = real.parent.name if is_part else None
            disk = sys_block / (parent or node.name)
            rows.append({
                'name': node.name,
                'parent': parent,
                'partition': int((node / 'partition').read_text().strip()) if is_part else None,
                'sectors': int((node / 'size').read_text().strip()),
                'logical': int((disk / 'queue/logical_block_size').read_text().strip()),
                'dev': (node / 'dev').read_text().strip(),
                'ro': int((node / 'ro').read_text().strip()),
                'realpath': str(real),
            })
        except (OSError, ValueError):
            return None
    return rows


def discover_and_protect_blocks(disk_size, valid_sizes, sys_block=Path('/sys/class/block'),
                                dev_root=Path('/dev'), set_ro=set_block_ro, timeout=30.0):
    def ready():
        rows = scan_block_inventory(sys_block, dev_root)
        if not rows or len(rows) != EXPECTED_BLOCK_COUNT:
            return None
        parents = [r for r in rows if r['parent'] is None and r['sectors'] * 512 == disk_size and r['logical'] == 4096]
        if len(parents) != 1:
            return None
        targets = [r for r in rows if r['parent'] == parents[0]['name'] and r['partition'] == 75
                   and r['sectors'] * 512 in valid_sizes]
        if len(targets) != 1:
            return None
        return rows

    rows = _wait_for(ready, '80 UFS block devices', timeout=timeout, interval=0.015)
    for row in rows:
        set_ro(dev_root / row['name'], 1)
        row['ro'] = 1
    return rows


def check_identity(policy_mod, release=None, machine=None, euid=None, pid=None,
                   serial_path='/sys/firmware/devicetree/base/unihertz,reviewed-device-serial',
                   modprobe_path='/proc/sys/kernel/modprobe',
                   tainted_path='/proc/sys/kernel/tainted',
                   mountinfo_path='/proc/self/mountinfo',
                   proc_modules_path='/proc/modules'):
    if pid is None:
        pid = os.getpid()
    if euid is None:
        euid = os.geteuid()
    if release is None or machine is None:
        u = os.uname()
        release = u.release if release is None else release
        machine = u.machine if machine is None else machine
    policy_mod.need(pid == 1 and euid == 0, 'root PID1 only')
    policy_mod.need(machine == 'aarch64' and release == policy_mod.RELEASE, 'exact R89 AArch64 release')
    serial = policy_mod.read(serial_path, 128)
    policy_mod.need(serial == (policy_mod.SERIAL + '\0').encode('ascii'), 'exact reviewed serial')
    policy_mod.need(policy_mod.read(modprobe_path, 4096).strip() == b'', 'modprobe must remain disabled')
    policy_mod.need(policy_mod.read(tainted_path, 64).strip() in (b'0', b'4096'), 'clean taint baseline')
    mountinfo = policy_mod.read(mountinfo_path, 262144).decode('utf-8', 'replace').splitlines()
    roots = [line.split(' - ', 1)[1].split()[0] for line in mountinfo if line.split()[4] == '/']
    policy_mod.need(roots in (['rootfs'], ['ramfs'], ['tmpfs']), 'initial initramfs root required')
    for line in mountinfo:
        src = line.split(' - ', 1)[1].split()[1]
        policy_mod.need(not src.startswith(('/dev/sd', '/dev/mmcblk', '/dev/mapper/')), 'no physical mount before storage')
    loaded = _loaded_modules(proc_modules_path)
    policy_mod.need(loaded.issubset(ALLOWED_PRELOADED | set(policy_mod.ORDER)), 'unexpected preloaded module')
    return loaded


def _regulators_ready(reg_dir):
    try:
        return reg_dir.is_dir() and sum(1 for e in reg_dir.iterdir() if e.name.startswith('regulator.')) >= 2
    except OSError:
        return False


def bring_up_storage(policy_mod, manifest_modules, loaded=None, libc=None,
                     modules_dir=HERE / 'modules',
                     hba=Path('/sys/bus/platform/devices/112b0000.ufshci'),
                     phy=Path('/sys/bus/platform/devices/112a0000.ufs-phy'),
                     ccf_drv=Path('/sys/bus/platform/devices/titan2-ufs-boot-ro-live/driver'),
                     reg_dir=Path('/sys/devices/titan2-mt6363-ufs-inherited/regulator'),
                     ufs_bind=Path('/sys/bus/platform/drivers/ufshcd-mtk/bind'),
                     loader=load_verified_module,
                     sysfs_writer=_write_sysfs,
                     wait_fn=_wait_for):
    loaded = set() if loaded is None else set(loaded)

    def load_one(name):
        if name in loaded:
            return
        info = policy_mod.ARTIFACTS[name]
        leaf = info['leaf']
        pin = manifest_modules[leaf]
        policy_mod.need(pin == info['pin'], f'manifest/policy pin mismatch for {name}')
        loader(modules_dir / leaf, pin, libc=libc)
        loaded.add(name)

    for name in policy_mod.ORDER[:5]:
        load_one(name)

    if not (hba / 'driver').exists():
        sysfs_writer(hba / 'driver_override', policy_mod.CCF_HOLD + '\n')
    load_one(policy_mod.ORDER[5])
    wait_fn(lambda: ccf_drv.exists(), 'UFS CCF driver', timeout=10.0, interval=0.01)

    if not (hba / 'driver').exists():
        sysfs_writer(hba / 'driver_override', policy_mod.SUPPLIES_HOLD + '\n')
    load_one(policy_mod.ORDER[6])
    wait_fn(lambda: _regulators_ready(reg_dir), 'MT6363 UFS regulators', timeout=10.0, interval=0.01)

    wait_fn(lambda: (phy / 'driver').exists(), 'UFS PHY driver', timeout=10.0, interval=0.01)
    sysfs_writer(hba / 'power/control', 'on\n')
    sysfs_writer(phy / 'power/control', 'on\n')

    for name in policy_mod.ORDER[7:]:
        load_one(name)

    if not (hba / 'driver').exists():
        sysfs_writer(hba / 'driver_override', policy_mod.DRIVER + '\n')
        sysfs_writer(ufs_bind, hba.name + '\n')
    wait_fn(lambda: (hba / 'driver').exists(), 'UFS HBA driver bind', timeout=10.0, interval=0.01)


def replay_dirty_journal(parent_dev, target_dev, fs_mod, policy_mod,
                         tools_dir=HERE / 'fs-tools', set_ro=set_block_ro,
                         run_cmd=subprocess.run, verify_tool=_verify_file_pin):
    e2fsck = tools_dir / 'e2fsck'
    verify_tool(e2fsck, E2FSCK_PIN)
    _kmsg(f'replaying dirty ext4 journal on {target_dev}')
    set_ro(parent_dev, 0)
    set_ro(target_dev, 0)
    env = {'PATH': '/bin', 'LD_LIBRARY_PATH': str(tools_dir / 'lib'), 'E2FSPROGS_SKIP_PROGRESS': '1'}
    done = run_cmd(
        [str(e2fsck), '-p', '-E', 'journal_only', str(target_dev)],
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=180,
    )
    policy_mod.need(done.returncode in (0, 1), f'e2fsck journal replay failed rc={done.returncode}')
    fd = os.open(str(target_dev), os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        os.fsync(fd)
        fcntl.ioctl(fd, BLKFLSBUF)
        raw = os.pread(fd, 1024, 1024)
    finally:
        os.close(fd)
    sb = fs_mod.superblock(raw, 'after-journal-replay')
    policy_mod.need(sb['clean_bit_and_no_recorded_error'] and not sb['needs_recovery'],
                    'filesystem not clean after journal replay')
    return sb


def verify_and_prepare_fs(rows, fs_mod, re_mod, policy_mod, dev_root=Path('/dev'),
                          set_ro=set_block_ro, replay_fn=replay_dirty_journal):
    target, parent = re_mod.selection(rows)
    parent_dev = dev_root / parent['name']
    target_dev = dev_root / target['name']
    t_fd = re_mod.opened(target, ro=1)
    try:
        d_fd = re_mod.opened(parent, ro=1)
        try:
            gpt = fs_mod.read_gpt(d_fd)
            fs_mod.gpt_sysfs(gpt, rows, parent)
            sb_raw = os.pread(t_fd, 1024, 1024)
        finally:
            os.close(d_fd)
    finally:
        os.close(t_fd)

    sb = fs_mod.superblock(sb_raw, 'fast-boot')
    replayed = False
    if sb['needs_recovery']:
        policy_mod.need(
            sb['feature_incompat'] == 70
            and sb['state'] in (0, 1)
            and sb['error_count'] == 0
            and 0 <= sb['last_orphan'] <= sb['inodes']
            and sb_raw[208:224] == bytes(16)
            and int.from_bytes(sb_raw[228:232], 'little') == 0,
            'dirty filesystem outside supported journal-only recovery',
        )
        replay_fn(parent_dev, target_dev, fs_mod, policy_mod)
        replayed = True
    else:
        policy_mod.need(sb['clean_bit_and_no_recorded_error'], 'dirty or error ext4 superblock')
        set_ro(parent_dev, 0)
        set_ro(target_dev, 0)

    re_mod.verify_inventory(rows, writable=True)
    return target, parent, replayed


def only_pid1():
    for entry in Path('/proc').iterdir():
        if not entry.name.isdigit():
            continue
        try:
            if (entry / 'exe').exists() and int(entry.name) != 1:
                raise ValueError('sole userspace PID1 required')
        except FileNotFoundError:
            continue


def run(plan=None, manifest_data=None, hooks=None, mods=None):
    if mods is None:
        import filesystem as fs_mod
        import policy as policy_mod
        import root_entry as re_mod
    else:
        fs_mod, policy_mod, re_mod = mods

    hooks = hooks or {}
    t_start = time.monotonic()
    _prefer_big_cores()

    if plan is None:
        plan = policy_mod.json_read(policy_mod.read(HERE / 'boot.json', 131072))
    if manifest_data is None:
        manifest_data = policy_mod.json_read(policy_mod.read(HERE / 'manifest.json', 131072))

    loaded = hooks.get('check_identity', check_identity)(policy_mod)
    t_id = time.monotonic()

    hooks.get('bring_up_storage', bring_up_storage)(policy_mod, manifest_data['modules'], loaded=loaded)
    t_mod = time.monotonic()

    rows = hooks.get('discover', discover_and_protect_blocks)(fs_mod.DISK_SIZE, set(fs_mod.LAYOUTS))
    t_disc = time.monotonic()

    if hooks.get('split_requested', lambda: os.path.exists('/run/titan2-split-request'))():
        import split_disk
        return split_disk.run()
    if hooks.get('android_requested', lambda: os.path.exists('/run/titan2-android-request'))():
        import slot_boot
        return slot_boot.enter_android_after_storage()

    target, _parent, replayed = hooks.get('prepare_fs', verify_and_prepare_fs)(rows, fs_mod, re_mod, policy_mod)
    t_fs = time.monotonic()

    mount_fn = hooks.get('mount', re_mod.libc_mount)
    unmount_fn = hooks.get('unmount', re_mod.ordinary_unmount)
    inspect_fn = hooks.get('inspect_tree', re_mod.inspect_tree)
    runtime_fn = hooks.get('runtime', re_mod.runtime)
    exec_fn = hooks.get('execve', os.execve)
    run_root = Path(hooks.get('run_root', '/run'))

    mount_fn('/dev/' + target['name'], re_mod.STORAGE, 'ext4',
             re_mod.NOSUID | re_mod.NODEV, 'nodiscard,errors=remount-ro')
    inspect_fn(plan, os.makedev(*map(int, target['dev'].split(':'))))

    for sub in ('systemd', 'systemd/system', 'systemd/network', 'native-r61', 'sshd'):
        path = run_root / sub
        policy_mod.need(not os.path.lexists(path), f'fresh runtime path required: {path}')
        path.mkdir(mode=0o755)
        path.chmod(0o755)
    runtime_fn(plan)
    t_end = time.monotonic()

    timing = {
        'fast_early': True,
        'identity_ms': round((t_id - t_start) * 1000, 1),
        'storage_modules_ms': round((t_mod - t_id) * 1000, 1),
        'ufs_discover_ms': round((t_disc - t_mod) * 1000, 1),
        'fs_verify_ms': round((t_fs - t_disc) * 1000, 1),
        'mount_runtime_ms': round((t_end - t_fs) * 1000, 1),
        'total_early_ms': round((t_end - t_start) * 1000, 1),
        'journal_replayed': replayed,
    }
    try:
        (run_root / 'titan2-boot-timing.json').write_text(json.dumps(timing, sort_keys=True) + '\n')
    except OSError:
        pass
    _kmsg(f"fast-early ready in {timing['total_early_ms']} ms (replayed={replayed})")

    mount_fn(re_mod.ROOT, re_mod.NEW, None, re_mod.BIND, None)
    unmount_fn(re_mod.STORAGE)
    for name in ('dev', 'sys', 'proc', 'run'):
        mount_fn('/' + name, re_mod.NEW / name, None, re_mod.MOVE, None)

    hooks.get('restore_cores', _restore_all_cores)()
    return exec_fn(
        '/bin/busybox',
        ['/bin/busybox', 'switch_root', str(re_mod.NEW), '/usr/lib/systemd/systemd', '--unit=titan2-native.target'],
        {'PATH': '/usr/sbin:/usr/bin:/sbin:/bin', 'LANG': 'C', 'LC_ALL': 'C'},
    )


def _hold_reason(error):
    reason = {
        'error': str(error)[:2048],
        'class': type(error).__name__,
        'fast_early': True,
        'no_retry': True,
    }
    _kmsg(f'HOLD {type(error).__name__}: {error}')
    try:
        fd = os.open('/run/native-r61-early-HOLD.json', os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        with os.fdopen(fd, 'w', encoding='utf-8') as stream:
            json.dump(reason, stream, sort_keys=True)
    except BaseException:
        pass


def idle(error):
    _hold_reason(error)
    try:
        if Path('/dev/ttyGS0').exists():
            os.spawnl(os.P_NOWAIT, '/bin/busybox', '/bin/busybox', 'setsid', '/bin/busybox',
                      'getty', '-L', '-n', '-l', '/r89/rescue.sh', '115200', 'ttyGS0', 'vt100')
    except BaseException:
        pass
    while True:
        try:
            while os.waitpid(-1, os.WNOHANG)[0] > 0:
                pass
        except ChildProcessError:
            pass
        time.sleep(1)


def main():
    Path('/run/early-started').write_text('1')
    if os.getpid() != 1:
        raise RuntimeError('genuine PID1 only')
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    try:
        run()
    except BaseException as error:
        idle(error)


if __name__ == '__main__':
    main()
