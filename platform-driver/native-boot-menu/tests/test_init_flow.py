import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parents[1]
CACHE = HERE.parent / '.cache'
MENU_BIN = Path(os.environ.get('TITAN2_MENU_DISPLAY', str(HERE / 'graphics/menu-display')))
if not MENU_BIN.exists() or not (CACHE / 'native-r52-progress-root-r1').exists():
    raise unittest.SkipTest('local R89 build inputs are absent')
spec = importlib.util.spec_from_file_location('build_cpio', HERE / 'build_cpio.py')
builder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(builder)

FAKE_BB = r'''#!/usr/bin/python3
import json,os,sys
args=sys.argv[1:]
with open(os.environ['FAKE_LOG'],'a') as f:f.write(json.dumps(args)+'\n')
if not args:raise SystemExit(99)
if args[0]=='uname':print(os.environ['FAKE_RELEASE']);raise SystemExit(0)
if args[0]=='mount':raise SystemExit(0)
if args[0]=='printf':os.execv('/usr/bin/printf',['printf',*args[1:]])
if args[0]=='cat':os.execv('/bin/cat',['cat',*args[1:]])
if args[0]=='timeout':
 if '/r89/gadget.sh' in args:
  with open(os.environ['FAKE_LOG'],'a') as f:f.write('"gadget"\n')
  raise SystemExit(int(os.environ.get('GADGET_RC','0')))
 raise SystemExit(99)
if args[0]=='sleep':
 if args[1:] in (['0.2'],['1']):raise SystemExit(0)
 with open(os.environ['FAKE_LOG'],'a') as f:f.write('"hold-sleep"\n')
 raise SystemExit(99)
if args[0] in ('setsid','getty'):
 with open(os.environ['FAKE_LOG'],'a') as f:f.write('"hold-getty"\n')
 raise SystemExit(0)
raise SystemExit(99)
'''
FAKE_PYTHON = r'''#!/usr/bin/python3
import json,os,sys
args=sys.argv[1:]
kind='selector' if '/r89/selector.py' in args else 'early' if '/r89/early.py' in args else 'unknown'
with open(os.environ['FAKE_LOG'],'a') as f:f.write(json.dumps(kind)+'\n')
raise SystemExit(int(os.environ.get(kind.upper()+'_RC','0')))
'''


class InitFlowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.output = Path(cls.temp.name) / 'candidate'
        builder.build(cls.output)
        cls.init = (cls.output / 'initramfs_data.cpio').read_bytes()
        rows = builder.newc.parse(cls.init)
        cls.init_script = rows['/init'][1].decode()

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_case(self, release=builder.EXPECTED_RELEASE, gadget_rc=0, selector_rc=0, early_rc=0):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            bb = root / 'busybox'
            bb.write_text(FAKE_BB)
            bb.chmod(0o755)
            python = root / 'python'
            python.write_text(FAKE_PYTHON)
            python.chmod(0o755)
            log = root / 'events.jsonl'
            modprobe = root / 'modprobe'
            modprobe.write_bytes(b'')
            ready = root / 'ready'
            script = self.init_script.replace('BB=/bin/busybox', f'BB={bb}')
            script = script.replace('[ "$$" = 1 ]', '[ "$FAKE_PID" = 1 ]')
            script = script.replace('/proc/sys/kernel/modprobe', str(modprobe))
            script = script.replace('/run/selector-start', str(root / 'selector-start'))
            script = script.replace('/run/selector-failed', str(root / 'selector-failed'))
            script = script.replace('/run/native-usb-acm-ready-r1', str(ready))
            script = script.replace('/sys/bus/i2c/devices/i2c-*', '/sys/bus/i2c/devices/i2c-0')
            script = script.replace('/usr/bin/python3.12', str(python))
            init = root / 'init'
            init.write_text(script)
            env = dict(os.environ, FAKE_LOG=str(log), FAKE_PID='1', FAKE_RELEASE=release,
                       GADGET_RC=str(gadget_rc), SELECTOR_RC=str(selector_rc), EARLY_RC=str(early_rc))
            completed = subprocess.run(['/bin/sh', str(init)], env=env, capture_output=True, timeout=15)
            events = [json.loads(line) for line in log.read_text().splitlines()] if log.exists() else []
            named = [event for event in events if isinstance(event, str)]
            return completed, named

    def test_native_order_is_gadget_menu_early(self):
        completed, events = self.run_case()
        self.assertEqual(events, ['gadget', 'selector', 'early'])
        self.assertEqual(completed.returncode, 0)

    def test_selector_failure_holds_without_early(self):
        completed, events = self.run_case(selector_rc=23)
        self.assertEqual(events, ['gadget', 'selector', 'hold-sleep'])
        self.assertNotEqual(completed.returncode, 0)

    def test_gadget_failure_never_reaches_menu(self):
        completed, events = self.run_case(gadget_rc=20)
        self.assertEqual(events, ['gadget', 'hold-sleep'])
        self.assertNotEqual(completed.returncode, 0)

    def test_wrong_release_holds_before_gadget(self):
        completed, events = self.run_case(release='wrong')
        self.assertEqual(events, ['hold-sleep'])
        self.assertNotEqual(completed.returncode, 0)


if __name__ == '__main__':
    unittest.main()
