import errno
import hashlib
import json
import os
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parents[1]
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import fast_early as fe


class FakePolicy:
    RELEASE = '7.2.0-native-t2-vt-no-binder-native-front-r89'
    SERIAL = 'TITAN20000000001'
    ORDER = (
        'crc16', 'jbd2', 'mbcache', 'ext4', 'loop',
        'titan2_ufs_boot_ro_live', 'titan2_mt6363_ufs_inherited',
        'ufshcd_core', 'ufshcd_pltfrm', 'ufs_mediatek',
    )
    CCF_HOLD = 'titan2-native-ufs-boot-ro-r1'
    SUPPLIES_HOLD = 'titan2-native-ufs-supplies-r1'
    DRIVER = 'ufshcd-mtk'

    @staticmethod
    def need(ok, why):
        if not ok:
            raise ValueError(why)

    @staticmethod
    def read(path, cap):
        return Path(path).read_bytes()[:cap]


class FastEarlyTests(unittest.TestCase):
    def test_load_verified_module_accepts_exact_pin_and_rejects_tamper(self):
        with tempfile.TemporaryDirectory() as folder:
            mod = Path(folder) / 'sample.ko'
            payload = b'ELF-fake-module-body-12345'
            mod.write_bytes(payload)
            pin = {'bytes': len(payload), 'sha256': hashlib.sha256(payload).hexdigest()}

            calls = []
            libc = mock.MagicMock()

            def fake_syscall(num, fd, params, flags):
                calls.append((num.value, os.lseek(fd.value, 0, os.SEEK_CUR), params.value, flags.value))
                return 0

            libc.syscall.side_effect = fake_syscall
            fe.load_verified_module(mod, pin, libc=libc)
            self.assertEqual(calls, [(fe.SYS_FINIT_MODULE, 0, b'', 0)])

            bad_pin = {'bytes': len(payload), 'sha256': '0' * 64}
            with self.assertRaises(ValueError):
                fe.load_verified_module(mod, bad_pin, libc=libc)
            self.assertEqual(len(calls), 1)

            bad_size = {'bytes': len(payload) + 1, 'sha256': pin['sha256']}
            with self.assertRaises(ValueError):
                fe.load_verified_module(mod, bad_size, libc=libc)
            self.assertEqual(len(calls), 1)

    def test_load_verified_module_allows_eexist_and_raises_other_errno(self):
        with tempfile.TemporaryDirectory() as folder:
            mod = Path(folder) / 'sample.ko'
            payload = b'module-bytes'
            mod.write_bytes(payload)
            pin = {'bytes': len(payload), 'sha256': hashlib.sha256(payload).hexdigest()}
            libc = mock.MagicMock()
            libc.syscall.return_value = -1

            with mock.patch.object(fe.ctypes, 'get_errno', return_value=errno.EEXIST):
                fe.load_verified_module(mod, pin, libc=libc)
            with mock.patch.object(fe.ctypes, 'get_errno', return_value=errno.ENOEXEC):
                with self.assertRaises(OSError):
                    fe.load_verified_module(mod, pin, libc=libc)

    def test_check_identity_accepts_valid_and_rejects_bad_serial_or_taint(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            serial = root / 'serial'
            modprobe = root / 'modprobe'
            tainted = root / 'tainted'
            mountinfo = root / 'mountinfo'
            modules = root / 'modules'
            serial.write_bytes(b'TITAN20000000001\0')
            modprobe.write_bytes(b'\n')
            tainted.write_bytes(b'4096\n')
            mountinfo.write_text('1 1 0:2 / / rw - rootfs rootfs rw\n')
            modules.write_text('titan2_lk_kms 16384 0 - Live 0x0 (O)\n')

            loaded = fe.check_identity(
                FakePolicy, release=FakePolicy.RELEASE, machine='aarch64', euid=0, pid=1,
                serial_path=serial, modprobe_path=modprobe, tainted_path=tainted,
                mountinfo_path=mountinfo, proc_modules_path=modules,
            )
            self.assertEqual(loaded, {'titan2_lk_kms'})

            serial.write_bytes(b'OTHER00000000000\0')
            with self.assertRaises(ValueError):
                fe.check_identity(
                    FakePolicy, release=FakePolicy.RELEASE, machine='aarch64', euid=0, pid=1,
                    serial_path=serial, modprobe_path=modprobe, tainted_path=tainted,
                    mountinfo_path=mountinfo, proc_modules_path=modules,
                )
            serial.write_bytes(b'TITAN20000000001\0')

            tainted.write_bytes(b'12288\n')
            with self.assertRaises(ValueError):
                fe.check_identity(
                    FakePolicy, release=FakePolicy.RELEASE, machine='aarch64', euid=0, pid=1,
                    serial_path=serial, modprobe_path=modprobe, tainted_path=tainted,
                    mountinfo_path=mountinfo, proc_modules_path=modules,
                )

    def test_bring_up_storage_follows_exact_r89_sequence(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            hba = root / '112b0000.ufshci'
            phy = root / '112a0000.ufs-phy'
            ccf_drv = root / 'ccf_drv'
            reg_dir = root / 'regulators'
            ufs_bind = root / 'bind'
            (hba / 'power').mkdir(parents=True)
            (phy / 'power').mkdir(parents=True)
            (phy / 'driver').mkdir()
            ccf_drv.mkdir()
            (reg_dir / 'regulator.2').mkdir(parents=True)
            (reg_dir / 'regulator.3').mkdir(parents=True)

            policy = types.SimpleNamespace(
                ORDER=FakePolicy.ORDER,
                CCF_HOLD=FakePolicy.CCF_HOLD,
                SUPPLIES_HOLD=FakePolicy.SUPPLIES_HOLD,
                DRIVER=FakePolicy.DRIVER,
                need=FakePolicy.need,
                ARTIFACTS={
                    name: {'leaf': name.replace('_', '-') + '.ko', 'pin': {'bytes': 10, 'sha256': 'a' * 64}}
                    for name in FakePolicy.ORDER
                },
            )
            manifest_modules = {v['leaf']: v['pin'] for v in policy.ARTIFACTS.values()}
            events = []

            def fake_loader(path, pin, libc=None):
                events.append(('load', Path(path).name))

            def fake_writer(path, text):
                events.append(('sysfs', Path(path).name, text.strip()))
                if Path(path) == ufs_bind:
                    (hba / 'driver').mkdir()

            fe.bring_up_storage(
                policy, manifest_modules, loaded=set(), modules_dir=root,
                hba=hba, phy=phy, ccf_drv=ccf_drv, reg_dir=reg_dir, ufs_bind=ufs_bind,
                loader=fake_loader, sysfs_writer=fake_writer,
            )
            self.assertEqual(events, [
                ('load', 'crc16.ko'),
                ('load', 'jbd2.ko'),
                ('load', 'mbcache.ko'),
                ('load', 'ext4.ko'),
                ('load', 'loop.ko'),
                ('sysfs', 'driver_override', 'titan2-native-ufs-boot-ro-r1'),
                ('load', 'titan2-ufs-boot-ro-live.ko'),
                ('sysfs', 'driver_override', 'titan2-native-ufs-supplies-r1'),
                ('load', 'titan2-mt6363-ufs-inherited.ko'),
                ('sysfs', 'control', 'on'),
                ('sysfs', 'control', 'on'),
                ('load', 'ufshcd-core.ko'),
                ('load', 'ufshcd-pltfrm.ko'),
                ('load', 'ufs-mediatek.ko'),
                ('sysfs', 'driver_override', 'ufshcd-mtk'),
                ('sysfs', 'bind', '112b0000.ufshci'),
            ])

    def test_run_clean_boot_mounts_directly_and_restores_cores_before_switch_root(self):
        with tempfile.TemporaryDirectory() as folder:
            run_root = Path(folder)
            events = []
            fs_mod = types.SimpleNamespace(DISK_SIZE=511839305728, LAYOUTS={322122547200: ('linuxdata', 19660800)})
            re_mod = types.SimpleNamespace(
                STORAGE=Path('/storage'),
                ROOT=Path('/storage/.native-root-stage-r2/root'),
                NEW=Path('/newroot'),
                NOSUID=2,
                NODEV=4,
                BIND=4096,
                MOVE=8192,
                libc_mount=None,
                ordinary_unmount=None,
                inspect_tree=None,
                runtime=None,
            )
            target = {'name': 'sdc75', 'dev': '259:59'}
            parent = {'name': 'sdc', 'dev': '8:32'}

            hooks = {
                'check_identity': lambda p: (events.append('identity'), set())[1],
                'bring_up_storage': lambda p, m, loaded=None: events.append('storage'),
                'discover': lambda sz, lay: (events.append('discover'), [{'name': 'sdc75'}])[1],
                'split_requested': lambda: False,
                'android_requested': lambda: False,
                'prepare_fs': lambda rows, fs, re, p: (events.append('prepare_fs'), (target, parent, False))[1],
                'mount': lambda src, dst, kind, flags, data: events.append(('mount', str(src), str(dst), kind, flags)),
                'unmount': lambda dst: events.append(('unmount', str(dst))),
                'inspect_tree': lambda plan, dev: events.append(('inspect_tree', dev)),
                'runtime': lambda plan: events.append('runtime'),
                'restore_cores': lambda: events.append('restore_cores'),
                'execve': lambda path, argv, env: (events.append(('execve', path, argv)), 'SWITCHED')[1],
                'run_root': run_root,
            }
            result = fe.run(plan={'ok': True}, manifest_data={'modules': {}}, hooks=hooks, mods=(fs_mod, FakePolicy, re_mod))
            self.assertEqual(result, 'SWITCHED')
            self.assertIn('restore_cores', events)
            self.assertLess(events.index('restore_cores'), len(events) - 1)
            self.assertEqual(events[-1][0], 'execve')
            self.assertEqual(events[-1][2][1], 'switch_root')
            timing = json.loads((run_root / 'titan2-boot-timing.json').read_text())
            self.assertTrue(timing['fast_early'])
            self.assertFalse(timing['journal_replayed'])


if __name__ == '__main__':
    unittest.main()
