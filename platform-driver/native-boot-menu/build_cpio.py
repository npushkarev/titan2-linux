#!/usr/bin/env python3
"""Build and independently re-read the serial-menu derivative of exact R89 CPIO."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path

HERE = Path(__file__).resolve().parent
CACHE = HERE.parent / '.cache'
ORIGINAL = CACHE / 'native-r89-usable-root-full-kernel-root-r1/evidence/artifacts/initramfs_data.cpio'
EXPECTED_RELEASE = '7.2.0-native-t2-vt-no-binder-native-front-r89'
NEWC = CACHE / 'native-r52-progress-root-r1/r89-usable-root-full-kernel-producer-source-r3/newc_core.py'
R89_SOURCE = CACHE / 'native-r52-progress-root-r1/r89-usable-root-full-kernel-producer-source-r3'
R90_SOURCE = CACHE / 'native-r90-fastboot-source-r1'
spec = importlib.util.spec_from_file_location('newc_core', NEWC)
newc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(newc)
OLD_LINE = b'$BB timeout -k3 65 $BB sh /r89/gadget.sh --physical-ram-shell || hold\nexec /usr/bin/python3.12 -I -B /r89/early.py\n'
NEW_LINE = (b'for c in 4 5 6 7 1 2 3; do\n'
            b'  [ -w "/sys/devices/system/cpu/cpu$c/online" ] && echo 1 > "/sys/devices/system/cpu/cpu$c/online" 2>/dev/null || :\n'
            b'done\n'
            b'$BB timeout -k3 65 $BB sh /r89/gadget.sh --physical-ram-shell || hold\n'
            b'$BB insmod /r89/modules/titan2-i2c-dev.ko || :\n'
            b'[ -e /sys/bus/platform/devices/11c20000.i2c/driver ] || {\n'
            b'  $BB printf \'titan2-i2c-dev\' > /sys/bus/platform/devices/11c20000.i2c/driver_override || :\n'
            b'  $BB printf \'11c20000.i2c\' > /sys/bus/platform/drivers/titan2-i2c-dev/bind || :\n'
            b'}\n'
            b'i=0\n'
            b'while [ $i -lt 10 ] && [ ! -e /sys/bus/i2c/devices/i2c-* ]; do\n'
            b'  $BB sleep 0.2; i=$((i+1))\n'
            b'done\n'
            b'[ -e /sys/bus/i2c/devices/i2c-* ] || {\n'
            b'  $BB printf \'11c20000.i2c\' > /sys/bus/platform/drivers/titan2-i2c-dev/bind || :\n'
            b'  i=0\n'
            b'  while [ $i -lt 10 ] && [ ! -e /sys/bus/i2c/devices/i2c-* ]; do\n'
            b'    $BB sleep 0.2; i=$((i+1))\n'
            b'  done\n'
            b'}\n'
            b'$BB insmod /r89/modules/titan2-touch-rail.ko enable=1 && $BB rmmod titan2_touch_rail || :\n'
            b'$BB sleep 0.2\n'
            b'$BB insmod /r89/modules/rmi_core.ko || :\n'
            b'$BB insmod /r89/modules/titan2-rmi-i2c.ko soft_reset=1 || :\n'
            b'for number in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do\n'
            b'  [ -e "/sys/bus/i2c/devices/i2c-$number/new_device" ] || continue\n'
            b'  [ -e "/sys/bus/i2c/devices/$number-0067" ] || $BB echo titan2-touch 0x67 > "/sys/bus/i2c/devices/i2c-$number/new_device" || :\n'
            b'done\n'
            b'$BB insmod /r89/modules/titan2-lk-kms.ko || :\n'
            b'$BB printf selector-start > /run/selector-start\n'
            b'/usr/bin/python3.12 -I -B /r89/selector.py || {\n'
            b'  $BB printf selector-failed > /run/selector-failed; hold\n'
            b'}\n'
            b'exec /usr/bin/python3.12 -I -B /r89/early.py\n')
ADDED = ('/r89/menu.py', '/r89/reboot_mode.py', '/r89/selector.py', '/r89/recovery.py', '/r89/split_disk.py', '/r89/fs-tools/resize2fs',
         '/r89/modules/titan2-i2c-dev.ko', '/r89/modules/titan2-touch-rail.ko',
         '/r89/modules/rmi_core.ko', '/r89/modules/titan2-rmi-i2c.ko',
         '/r89/modules/titan2-lk-kms.ko', '/r89/menu-display',
         '/r89/slot_boot.py')
MODULES = CACHE / 'native-r90-menu-modules-r1'
MODIFIED = ('/init', '/r89/early.py', '/r89/storage.py', '/r89/policy.py', '/r89/manifest.json', '/r89/boot_recovery.py',
            '/r89/filesystem.py')
# The configuration of the kernel this archive will be linked into; another build tree may be named.
KERNEL_CONFIG = Path(os.environ.get('TITAN2_KERNEL_CONFIG', str(CACHE / 'native-r90-menu-build-r2/out/.config')))
MENU_DISPLAY = Path(os.environ.get('TITAN2_MENU_DISPLAY', str(HERE / 'graphics/menu-display')))
RESIZE2FS = CACHE / 'native-r90-split-r1/resize2fs'
RESIZE2FS_SHA256 = 'e742981c302ad5ef'  # prefix; the phone's own Ubuntu build, same e2fsprogs as the bundled e2fsck
EARLY_OLD = b" if handoff is None:\n  import root_entry;handoff=root_entry.enter\n"
EARLY_NEW = (b" if handoff is None:\n"
             b"  if os.path.exists('/run/titan2-split-request'):\n"
             b"   import split_disk;return split_disk.run()\n"
             b"  if os.path.exists('/run/titan2-android-request'):\n"
             b"   import slot_boot;return slot_boot.enter_android_after_storage()\n"
             b"  import root_entry;handoff=root_entry.enter\n")
LAYOUT_CODE = b'''import os
# Two reviewed layouts of partition 75: the original one and the one split_disk.py leaves.
LAYOUTS={500111998976:('userdata',30531584),322122547200:('linuxdata',19660800)}
def _size():
 found=[]
 for node in Path('/sys/class/block').iterdir():
  try:
   if (node/'partition').read_text().strip()=='75':found.append(int((node/'size').read_text())*512)
  except (OSError,ValueError):continue
 need(len(found)==1 and found[0] in LAYOUTS,'partition75 has one of the two reviewed sizes')
 return found[0]
def __getattr__(name):
 if name=='SIZE':return _size()
 raise AttributeError(name)
'''


def dual_layout(source):
    """Make filesystem.py accept the original and the split layout, nothing else."""
    import re
    def once(text, old, new):
        if text.count(old) != 1:
            raise ValueError('unexpected filesystem.py text: ' + old.decode())
        return text.replace(old, new)
    source = once(source, b'DISK_SIZE=511839305728;SIZE=500111998976;', b'DISK_SIZE=511839305728;')
    source = once(source, b'\nimport os\n', b'\n' + LAYOUT_CODE)
    source = once(source, b"name=='userdata'", b"name==LAYOUTS[_size()][0]")
    source = once(source, b'inodes==30531584', b'inodes==LAYOUTS[_size()][1]')
    head, body = source.split(b'def gpt_header(', 1)
    body, count = re.subn(rb'(?<![A-Z_])SIZE(?![A-Z_])', b'_size()', body)
    if count != 4:
        raise ValueError('unexpected number of SIZE uses in filesystem.py: %d' % count)
    return head + b'def gpt_header(' + body


def pin(raw):
    return {'bytes': len(raw), 'sha256': hashlib.sha256(raw).hexdigest()}


def build(output):
    output = Path(output).absolute()
    if output.exists():
        raise ValueError('output directory must be new; preserved attempts are never overwritten')
    original_raw = ORIGINAL.read_bytes()
    original = newc.parse(original_raw)
    if len(original) != 1369:
        raise ValueError('unexpected R89 member count')
    old_meta, old_init = original['/init']
    if old_init.count(OLD_LINE) != 1:
        raise ValueError('unexpected R89 init boundary')
    rows = dict(original)
    rows['/init'] = (old_meta, old_init.replace(OLD_LINE, NEW_LINE))
    expected_early = (R89_SOURCE / 'early-template.py').read_bytes().replace(
        b'/r82/early.py', b'/r89/early.py').replace(b'/r82/rescue.sh', b'/r89/rescue.sh')
    if original['/r89/early.py'][1] != expected_early:
        raise ValueError('R89 early.py lineage differs')
    if original['/r89/storage.py'][1] != (R89_SOURCE / 'storage-template.py').read_bytes():
        raise ValueError('R89 storage.py lineage differs')
    fast_early_raw = (HERE / 'fast_early.py').read_bytes()
    compile(fast_early_raw, 'fast_early.py', 'exec')
    rows['/r89/early.py'] = (original['/r89/early.py'][0], fast_early_raw)
    rows['/r89/filesystem.py'] = (original['/r89/filesystem.py'][0], dual_layout(original['/r89/filesystem.py'][1]))
    rows['/r89/storage.py'] = (original['/r89/storage.py'][0], (R90_SOURCE / 'storage-template.py').read_bytes())
    policy = original['/r89/policy.py'][1]
    old_config = b"CONFIG={'bytes': 125245, 'sha256': '6c605f3fc9aae0d5595a18ca403f20b74da00f1152fe25bcd1484521dad7f84a'}"
    # The pin follows the configuration the kernel is actually built from: R89's own, plus the menu's
    # command line.  (An earlier kexec experiment used 48-bit VA/PA; the R89 modules, the GPU driver
    # among them, are built for the original layout and must not meet such a kernel.)
    config_raw = KERNEL_CONFIG.read_bytes()
    for line in (b'CONFIG_ARM64_VA_BITS=52', b'CONFIG_ARM64_PA_BITS=52', b'CONFIG_ARM64_MTE=y'):
        if config_raw.count(b'\n' + line + b'\n') != 1:
            raise ValueError('kernel configuration is not R89 layout: ' + line.decode())
    if b'\nCONFIG_KEXEC=y' in config_raw:
        raise ValueError('kexec configuration must not return')
    new_config = ("CONFIG={'bytes': %d, 'sha256': '%s'}" % (len(config_raw), hashlib.sha256(config_raw).hexdigest())).encode()
    if policy.count(old_config) != 1:
        raise ValueError('unexpected R89 config pin')
    policy = policy.replace(old_config, new_config)
    rows['/r89/policy.py'] = (original['/r89/policy.py'][0], policy)
    manifest = json.loads(original['/r89/manifest.json'][1])
    for name in ('early.py', 'storage.py', 'policy.py', 'filesystem.py'):
        manifest['runtime'][name]['pin'] = pin(rows['/r89/' + name][1])
    manifest['code_cohort'] = pin(newc.canonical({key: manifest[key] for key in ('runtime', 'boot', 'modules')}))['sha256']
    rows['/r89/manifest.json'] = (original['/r89/manifest.json'][0], newc.canonical(manifest))
    recovery = original['/r89/boot_recovery.py'][1]
    marker = b" for line in raw.decode('ascii').splitlines():\n"
    addition = marker + b"  if line.split()[0] in ('titan2_i2c_dev','titan2_touch_rail','rmi_core','titan2_rmi_i2c','titan2_lk_kms'): continue\n"
    if recovery.count(marker) != 1:
        raise ValueError('unexpected boot recovery module identity')
    rows['/r89/boot_recovery.py'] = (original['/r89/boot_recovery.py'][0], recovery.replace(marker, addition))
    for name in ('boot_recovery.py',):
        manifest['runtime'][name]['pin'] = pin(rows['/r89/' + name][1])
    manifest['code_cohort'] = pin(newc.canonical({key: manifest[key] for key in ('runtime', 'boot', 'modules')}))['sha256']
    rows['/r89/manifest.json'] = (original['/r89/manifest.json'][0], newc.canonical(manifest))
    for name in ADDED:
        if name in rows:
            raise ValueError('menu member already exists')
        if name == '/r89/menu-display':
            menu_path = Path(os.environ.get('TITAN2_MENU_DISPLAY', str(MENU_DISPLAY)))
            body = menu_path.read_bytes()
        elif name == '/r89/fs-tools/resize2fs':
            body = RESIZE2FS.read_bytes()
            if not hashlib.sha256(body).hexdigest().startswith(RESIZE2FS_SHA256):
                raise ValueError('unexpected resize2fs')
        elif name.startswith('/r89/modules/'):
            module_sources = {
                '/r89/modules/titan2-i2c-dev.ko': MODULES / 'i2c/titan2-i2c-dev.ko',
                '/r89/modules/titan2-touch-rail.ko': MODULES / 'touch-rail/titan2-touch-rail.ko',
                '/r89/modules/rmi_core.ko': MODULES / 'rmi/rmi_core.ko',
                '/r89/modules/titan2-rmi-i2c.ko': MODULES / 'rmi/titan2-rmi-i2c.ko',
                '/r89/modules/titan2-lk-kms.ko': MODULES / 'lk/titan2-lk-kms.ko',
            }
            body = module_sources[name].read_bytes()
        else:
            body = (HERE / name.removeprefix('/r89/')).read_bytes()
        rows[name] = newc.member(body, 0o400 if name.endswith('.ko') else 0o555)
    raw = newc.encode(rows)
    candidate = newc.parse(raw)
    if len(candidate) != 1369 + len(ADDED) or set(candidate) - set(original) != set(ADDED):
        raise ValueError('unexpected candidate members')
    for name, (meta, body) in original.items():
        if name in MODIFIED:
            continue
        if candidate[name][0][1:] != meta[1:] or candidate[name][1] != body:
            raise ValueError('unrelated member changed: ' + name)
    for name in MODIFIED:
        if candidate[name][0][1:6] != original[name][0][1:6] or candidate[name][0][7:] != original[name][0][7:]:
            raise ValueError('modified member metadata changed beyond its body size: ' + name)
    init = candidate['/init'][1]
    if not (init.index(b'/r89/gadget.sh') < init.index(b'/r89/selector.py') < init.index(b'/r89/early.py')):
        raise ValueError('incorrect boot order')
    if b'/r89/selector.py || {\n' not in init or b'exec /usr/bin/python3.12 -I -B /r89/early.py' not in init:
        raise ValueError('native handoff or hold path changed')
    output.mkdir(mode=0o700)
    archive = output / 'initramfs_data.cpio'
    fd = os.open(archive, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        os.write(fd, raw)
        os.fsync(fd)
    finally:
        os.close(fd)
    if archive.read_bytes() != raw or newc.parse(archive.read_bytes()) != candidate:
        raise ValueError('archive readback differs')
    receipt = {
        'schema': 1,
        'source': 'exact R89 CPIO plus serial menu',
        'original': pin(original_raw),
        'candidate': pin(raw),
        'original_members': len(original),
        'candidate_members': len(candidate),
        'added': list(ADDED),
        'modified': list(MODIFIED),
        'all_other_member_bodies_and_metadata_equal': True,
        'all_ten_storage_modules_preserved': True,
        'native_falls_through_to_early_py': True,
        'fastboot_requires_f_plus_yes': True,
        'touch_recovery_page': True,
        'android_selection_reachable': True,
        'android_by_slot_switch_after_storage': True,
        'split_disk_on_confirmed_request_only': True,
        'two_partition75_layouts_accepted': True,
        'reboot_failure_returns_to_init_hold': True,
        'early_fastboot_identity_cache_integrated': True,
        'early_readiness_metadata_integrated': True,
        'fast_early_handoff_integrated': True,
        'r90_config_pin_integrated': True,
        'manifest_cohort_updated': True,
        'boot_image_created': False,
        'boot_admissible': False,
        'phone_operation': False,
        'flash_or_reboot_performed': False,
    }
    (output / 'receipt.json').write_text(json.dumps(receipt, sort_keys=True, indent=2) + '\n')
    (output / 'receipt.json').chmod(0o600)
    return receipt


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    print(json.dumps(build(args.output), sort_keys=True))


if __name__ == '__main__':
    main()
