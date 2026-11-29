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
def png(name, px, filt=0):
    rows = b""
    for y in range(H):
        line = bytes(c for x in range(W) for c in px(x, y))
        if filt == 1:
            line = bytes((line[i] - (line[i - 3] if i >= 3 else 0)) & 255 for i in range(len(line)))
        rows += bytes([filt]) + line
    def chunk(k, b): return struct.pack(">I", len(b)) + k + b + struct.pack(">I", zlib.crc32(k + b))
    open(f"{d}/{name}.png", "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0))
                                          + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
scene = lambda x, y: (4 * x, 4 * y, 128 + 2 * (x - y))
other = lambda x, y: (255 - 3 * y, 60 + 2 * x, 200 - 3 * x)
png("ref", scene)
png("ref-sub", scene, 1)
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
