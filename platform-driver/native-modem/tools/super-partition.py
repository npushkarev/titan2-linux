#!/usr/bin/python3 -I
"""Lists the logical partitions in the super partition, read-only. With a name and an output path, also
copies that one out. Runs on the phone."""
import struct, sys
dev = '/dev/disk/by-partlabel/super'
f = open(dev, 'rb')
f.seek(4096)
magic, sz, csum = struct.unpack('<II32s', f.read(40))
assert magic == 0x616c4467, hex(magic)
metadata_max, slots, logical_block = struct.unpack('<III', f.read(12))
f.seek(4096 * 3)
h = f.read(256)
assert struct.unpack_from('<I', h, 0)[0] == 0x414c5030
hsize = struct.unpack_from('<I', h, 8)[0]
tables_size = struct.unpack_from('<I', h, 44)[0]
parts = struct.unpack_from('<III', h, 80)
extents = struct.unpack_from('<III', h, 92)
f.seek(4096 * 3 + hsize)
t = f.read(tables_size)
items = {}
for i in range(parts[1]):
    e = t[parts[0] + i * parts[2]:parts[0] + (i + 1) * parts[2]]
    name = e[:36].rstrip(b'\0').decode()
    attrs, first, count, group = struct.unpack_from('<IIII', e, 36)
    ext = []
    for j in range(first, first + count):
        x = t[extents[0] + j * extents[2]:extents[0] + (j + 1) * extents[2]]
        ext.append(struct.unpack('<QIQI', x))
    items[name] = ext
    print(name, 'MiB', sum(x[0] for x in ext) // 2048, 'extents', len(ext))
if len(sys.argv) > 2:
    with open(sys.argv[2], 'wb') as out:
        for sectors, kind, start, _ in items[sys.argv[1]]:
            assert kind == 0
            f.seek(start * 512)
            left = sectors * 512
            while left:
                b = f.read(min(left, 1 << 20))
                out.write(b)
                left -= len(b)
    print('copied', sys.argv[1])
