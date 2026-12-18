#!/usr/bin/env python3
"""Print the GPUEB firmware's shared status and frequency tables. Read-only."""
import mmap, os, struct, sys
BASE, SIZE = 0x7fe70000, 0x4000
fd = os.open('/dev/mem', os.O_RDONLY | os.O_SYNC)
m = mmap.mmap(fd, SIZE, mmap.MAP_SHARED, mmap.PROT_READ, offset=BASE)
w = struct.unpack('<%dI' % (SIZE // 4), m[:SIZE])
names = ['magic','oppidx_gpu','oppidx_stack','opp_num_gpu','opp_num_stack','signed_gpu','signed_stack','power_count',
  'buck_count','mtcmos_count','cg_count','active_count','temperature','tc_norm_gpu','tc_high_gpu','tc_norm_stack','tc_high_stack',
  'fgpu','fstack','con1_fgpu','con1_fstack','fmeter_fgpu','fmeter_fstack','vgpu','vstack','vsram_gpu','vsram_stack',
  'reg_vgpu','reg_vstack','reg_vsram_gpu','reg_vsram_stack','power_gpu','power_stack','max_power_gpu','max_power_stack',
  'min_power_gpu','min_power_stack']
if len(sys.argv) > 1 and sys.argv[1] == 'short':
    d = dict(zip(names, w))
    print('opp %d/%d f %d/%d fm %d/%d v %d/%d p %d/%d T %d' % (d['oppidx_gpu'], d['oppidx_stack'], d['fgpu'], d['fstack'],
          d['fmeter_fgpu'], d['fmeter_fstack'], d['vgpu'], d['vstack'], d['power_gpu'], d['power_stack'], d['temperature']))
    sys.exit(0)
for i, n in enumerate(names):
    v = w[i]
    print('%-16s %#x %d' % (n, v, v - (1 << 32) if v >> 31 else v))
# Each table row is six words: freq kHz, volt, vsram, posdiv, margin, power mW.
i, found = 0, []
while i + 12 < len(w):
    row = lambda k: w[k:k + 6]
    good = lambda r: 100000 <= r[0] <= 2500000 and 20000 <= r[1] <= 130000
    n = 0
    while i + (n + 1) * 6 <= len(w) and good(row(i + n * 6)) and (n == 0 or w[i + n * 6] <= w[i + (n - 1) * 6]):
        n += 1
    if n >= 4:
        found.append((i * 4, n))
        print('table at %#x rows %d' % (i * 4, n))
        for k in range(n):
            r = row(i + k * 6)
            print('  %2d %7d kHz %6.1f mV vsram %6.1f div %d margin %d %5d mW' % (k, r[0], r[1] / 100, r[2] / 100, r[3], r[4], r[5]))
        i += n * 6
    else:
        i += 1
