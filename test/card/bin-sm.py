#!/usr/bin/env python3


import struct, sys
data = open(sys.argv[1], 'rb').read()
sms, images, containers, other = set(), 0, 0, 0
covered = []
def elf_sm(e):
    f = struct.unpack_from('<I', data, e + 0x30)[0]
    return (f & 0xff) if data[e + 7] == 0x33 else ((f >> 8) & 0xff)
def is_cuda_elf(e):
    return data[e:e + 4] == b'\x7fELF' and data[e + 4] == 2 and data[e + 5] == 1 and struct.unpack_from('<H', data, e + 18)[0] == 190
o = data.find(struct.pack('<I', 0xBA55ED50))
while o >= 0:
    hs = struct.unpack_from('<H', data, o + 6)[0]; fs = struct.unpack_from('<Q', data, o + 8)[0]
    if hs >= 16 and o + hs + fs <= len(data):
        containers += 1
        p, lim = o + hs, o + hs + fs
        while p + 16 <= lim:
            ehs = struct.unpack_from('<I', data, p + 4)[0]; sz = struct.unpack_from('<Q', data, p + 8)[0]
            if ehs < 16 or p + ehs + sz > lim: break
            e = p + ehs
            if sz >= 64 and is_cuda_elf(e): sms.add(elf_sm(e)); images += 1
            else: other += 1
            p = e + sz
        covered.append((o, lim)); o = data.find(struct.pack('<I', 0xBA55ED50), lim)
    else:
        o = data.find(struct.pack('<I', 0xBA55ED50), o + 4)
e = data.find(b'\x7fELF')
while e >= 0:
    if not any(a <= e < b for a, b in covered) and e + 64 <= len(data) and is_cuda_elf(e): sms.add(elf_sm(e)); images += 1
    e = data.find(b'\x7fELF', e + 4)
print('sm=%s images=%d containers=%d other_entries=%d' % (','.join(str(s) for s in sorted(sms)) or 'none', images, containers, other))
