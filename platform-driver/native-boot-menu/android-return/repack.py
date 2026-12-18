#!/usr/bin/env python3
"""Put t2init in front of the stock first-stage init of init_boot.img (boot header v4, legacy LZ4 newc ramdisk)."""
import hashlib, os, struct, subprocess, sys
from pathlib import Path
HERE = Path(__file__).resolve().parent
STOCK = Path(os.environ.get('TITAN2_STOCK_INIT_BOOT', str(HERE.parents[2] / 'stock/2025111916_g71v78c2k_dfl_eea/init_boot.img')))
STOCK_SHA = '67074d815fa7a8b66af5d25182f328c837a3dd15da0db0dc48f813d2383c29f6'
SIZE = 8 * 1024 * 1024
def lz4(args, data):
    return subprocess.run(['docker', 'run', '--rm', '-i', '--platform', 'linux/arm64', 'telefon-native-arm64-kernel-builder:20261107-r4', 'lz4', *args], input=data, stdout=subprocess.PIPE, check=True).stdout
def entries(raw):
    pos = 0
    while True:
        assert raw[pos:pos + 6] == b'070701', pos
        f = [int(raw[pos + 6 + 8 * i: pos + 14 + 8 * i], 16) for i in range(13)]
        name = raw[pos + 110: pos + 110 + f[11] - 1].decode(); data_at = (pos + 110 + f[11] + 3) & ~3
        data = raw[data_at: data_at + f[6]]; pos = (data_at + f[6] + 3) & ~3
        yield f, name, data
        if name == 'TRAILER!!!': return
def pack(f, name, data):
    f = list(f); f[6] = len(data); f[11] = len(name) + 1
    head = b'070701' + b''.join(b'%08X' % v for v in f) + name.encode() + b'\0'
    head += bytes(-len(head) % 4)
    return head + data + bytes(-len(data) % 4)
image = STOCK.read_bytes(); assert hashlib.sha256(image).hexdigest() == STOCK_SHA and len(image) == SIZE
kernel, ramdisk, osv, hsize = struct.unpack_from('<4I', image, 8); version = struct.unpack_from('<I', image, 40)[0]
assert image[:8] == b'ANDROID!' and (kernel, hsize, version) == (0, 1584, 4)
cpio = lz4(['-d', '-c'], image[4096:4096 + ramdisk])
wrapper = (HERE / 't2init').read_bytes(); assert wrapper[:4] == b'\x7fELF' and wrapper[18:20] == b'\xb7\x00'
out = b''; seen = 0; top_ino = 0
rows = list(entries(cpio)); top_ino = max(f[0] for f, n, d in rows)
for f, name, data in rows:
    if name == 'init':
        seen += 1; assert f[1] & 0o170000 == 0o100000 and data[:4] == b'\x7fELF'
        out += pack(f, 'init', wrapper)
        g = list(f); g[0] = top_ino + 1
        out += pack(g, 'init.real', data)
    elif name == 'TRAILER!!!':
        out += pack(f, name, b'')
    else:
        assert name != 'init.real'; out += pack(f, name, data)
assert seen == 1
out += bytes(-len(out) % 512)
check = {n: d for f, n, d in entries(out)}; old = {n: d for f, n, d in entries(cpio)}
assert check['init'] == wrapper and check['init.real'] == old['init'] and {k: v for k, v in check.items() if k not in ('init', 'init.real')} == {k: v for k, v in old.items() if k != 'init'}
packed = lz4(['-l', '-12', '-c'], out); assert packed[:4] == bytes.fromhex('02214c18') and lz4(['-d', '-c'], packed) == out
header = bytearray(image[:4096]); struct.pack_into('<I', header, 12, len(packed))
new = bytes(header) + packed; assert len(new) <= SIZE - 4096, len(new)
new += bytes(SIZE - len(new))
(HERE / 'init_boot_b-return.img').write_bytes(new)
print('ramdisk', ramdisk, '->', len(packed), 'cpio', len(cpio), '->', len(out), 'sha256', hashlib.sha256(new).hexdigest()[:16], 'wrapper', len(wrapper))
