#!/usr/bin/env python3
# bin-sm.py BINARY: the CUDA machine code a linked binary carries, for test/card/kill-client.sh --run-model.
# Walks every fatbin container (magic 0xBA55ED50) in the file and every entry in it, as shim/cudart/fatbin.c does,
# and also counts bare CUDA ELF images (e_machine 190) outside the containers (the shim's own cubins). For each image,
# the SM is read by the driver's rule (shim/cudart/fatbin.c elf_sm). Prints one line:
#   sm=86 images=N containers=C other_entries=K       (sm lists every SM seen, comma-separated, ascending)
# other_entries counts container entries that are not an ELF (PTX, compressed); the run-model check wants 0 of them.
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
