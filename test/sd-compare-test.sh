#!/bin/bash
# New file (no macuda origin).
set -u
R=$(cd "$(dirname "$0")/.." && pwd -P)
C=$R/tools/sd-compare.py
T=$(mktemp -d "/private/tmp/sd-compare-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0; f=0
check() { n=$((n + 1)); if eval "$1"; then :; else f=$((f + 1)); echo "FAIL: $2"; sed 's/^/      /' "$T/o" | tail -4; fi; }

/usr/bin/python3 -I - "$T" <<'PY'
import random, struct, sys, zlib
d = sys.argv[1]
W = H = 64
def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else b if pb <= pc else c
def png(name, px, filt=0):
    rows, prev = b"", bytes(W * 3)
    for y in range(H):
        raw = bytes(c for x in range(W) for c in px(x, y))
        f = y % 5 if filt == "all" else filt
        out = bytearray()
        for i in range(len(raw)):
            a = raw[i - 3] if i >= 3 else 0
            b = prev[i]
            c = prev[i - 3] if i >= 3 else 0
            pred = [0, a, b, (a + b) // 2, paeth(a, b, c)][f]
            out.append((raw[i] - pred) & 255)
        rows += bytes([f]) + bytes(out)
        prev = raw
    def chunk(k, b): return struct.pack(">I", len(b)) + k + b + struct.pack(">I", zlib.crc32(k + b))
    open(f"{d}/{name}.png", "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0))
                                          + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
scene = lambda x, y: (4 * x, 4 * y, 128 + 2 * (x - y))
other = lambda x, y: (255 - 3 * y, 60 + 2 * x, 200 - 3 * x)
png("ref", scene)
png("ref-sub", scene, 1)
mix = lambda x, y: ((7 * x + 3 * y) % 256, (x * x + y) % 256, (x * y + 5) % 256)
png("mix", mix)
png("mix-filters", mix, "all")
thumb = {}
for by in range(0, H, 16):
    for bx in range(0, W, 16):
        cells = [scene(x, y) for y in range(by, by + 16) for x in range(bx, bx + 16)]
        thumb[(bx, by)] = tuple(sum(c[k] for c in cells) // len(cells) for k in range(3))
png("thumb", lambda x, y: thumb[(x - x % 16, y - y % 16)])
rnd = random.Random(1)
near = {(x, y): tuple(max(0, min(255, c + rnd.randint(-2, 2))) for c in scene(x, y)) for x in range(W) for y in range(H)}
png("near", lambda x, y: near[(x, y)])
png("other", other)
png("blank", lambda x, y: (30, 30, 30))
noise = {(x, y): tuple(rnd.randrange(256) for _ in range(3)) for x in range(W) for y in range(H)}
png("noise", lambda x, y: noise[(x, y)])
PY

cmp_() { /usr/bin/python3 -I "$C" "$@" > "$T/o" 2>&1; }
cmp_ "$T/ref.png" "$T/ref.png"; rc=$?
check '[ "$rc" = 0 ] && tail -1 "$T/o" | grep -qx PASS && grep -q "PSNR inf" "$T/o"' "identical images PASS (rc $rc)"
cmp_ "$T/ref-sub.png" "$T/ref.png"; rc=$?
check '[ "$rc" = 0 ] && grep -q "MAE 0.00" "$T/o"' "the same pixels through PNG filter 1 decode equal (rc $rc)"
cmp_ "$T/mix-filters.png" "$T/mix.png"; rc=$?
check 'grep -q "full-res MAE 0.00 PSNR inf" "$T/o"' "rows written with filters 0 to 4 (none, sub, up, average, paeth) decode to the same pixels (rc $rc)"
cmp_ "$T/thumb.png" "$T/ref.png"; rc=$?
check '[ "$rc" = 1 ] && grep -q "match: FAIL" "$T/o" && grep -q "not-noise: ok" "$T/o"' "a 4x4 thumbnail of the reference, upscaled, FAILs the 30 dB match (rc $rc)"
cmp_ "$T/near.png" "$T/ref.png"; rc=$?
check '[ "$rc" = 0 ] && grep -q "match: ok" "$T/o"' "a +-2 perturbation of the reference PASSes (rc $rc)"
cmp_ "$T/other.png" "$T/ref.png"; rc=$?
check '[ "$rc" = 1 ] && grep -q "match: FAIL" "$T/o" && grep -q "not-noise: ok" "$T/o"' "an unrelated image FAILs on the match alone (rc $rc)"
cmp_ "$T/blank.png"; rc=$?
check '[ "$rc" = 1 ] && grep -q "not-blank: FAIL" "$T/o"' "a blank image FAILs (rc $rc)"
cmp_ "$T/noise.png"; rc=$?
check '[ "$rc" = 1 ] && grep -q "not-blank: ok" "$T/o" && grep -q "not-noise: FAIL" "$T/o"' "a noise image FAILs as noise (rc $rc)"
cmp_ "$T/ref.png"; rc=$?
check '[ "$rc" = 0 ] && tail -1 "$T/o" | grep -qx PASS' "a plausible image alone PASSes the blank and noise checks (rc $rc)"
printf 'not a png' > "$T/bad.png"
cmp_ "$T/bad.png"; rc=$?
check '[ "$rc" != 0 ] && grep -q "not a PNG" "$T/o"' "a non-PNG is refused (rc $rc)"

printf 'sd-compare-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
