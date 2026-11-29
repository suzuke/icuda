# New file (no macuda origin).
import math
import struct
import sys
import zlib


def read_png(path):
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        sys.exit(f"{path}: not a PNG")
    pos, idat, hdr = 8, [], None
    while pos < len(data):
        n, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        pos += 12 + n
        if kind == b"IHDR":
            hdr = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat.append(body)
        elif kind == b"IEND":
            break
    w, h, depth, ctype, _, _, interlace = hdr
    bpp = {2: 3, 6: 4, 0: 1}.get(ctype)
    if depth != 8 or bpp is None or interlace:
        sys.exit(f"{path}: unsupported PNG (depth {depth}, colour type {ctype}, interlace {interlace})")
    raw = zlib.decompress(b"".join(idat))
    stride = w * bpp
    out = bytearray(h * stride)
    prev = bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 255
            elif f == 2:
                line[i] = (line[i] + b) & 255
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
            elif f != 0:
                sys.exit(f"{path}: bad filter {f} on row {y}")
        out[y * stride:(y + 1) * stride] = line
        prev = line
    rgb = bytearray(w * h * 3)
    for i in range(w * h):
        px = out[i * bpp:i * bpp + bpp]
        rgb[i * 3:i * 3 + 3] = px[:3] if bpp >= 3 else px * 3
    return w, h, rgb


def stats(w, h, rgb):
    lum = [(rgb[i] * 299 + rgb[i + 1] * 587 + rgb[i + 2] * 114) / 1000 for i in range(0, len(rgb), 3)]
    mean = sum(lum) / len(lum)
    std = math.sqrt(sum((v - mean) ** 2 for v in lum) / len(lum))
    grad = sum(abs(lum[y * w + x + 1] - lum[y * w + x]) for y in range(h) for x in range(w - 1)) / (h * (w - 1))
    colours = len({bytes(rgb[i:i + 3]) for i in range(0, len(rgb), 3)})
    return mean, std, grad / std if std else float("inf"), colours


def blocks(w, h, rgb, k):
    bw, bh = w // k, h // k
    out = []
    for by in range(bh):
        for bx in range(bw):
            for c in range(3):
                s = 0
                for y in range(by * k, by * k + k):
                    row = (y * w + bx * k) * 3 + c
                    s += sum(rgb[row:row + k * 3:3])
                out.append(s / (k * k))
    return out


def diff(a, b):
    mae = sum(abs(x - y) for x, y in zip(a, b)) / len(a)
    mse = sum((x - y) ** 2 for x, y in zip(a, b)) / len(a)
    return mae, (10 * math.log10(255 * 255 / mse) if mse else float("inf"))


def main():
    args = sys.argv[1:]
    if len(args) not in (1, 2):
        sys.exit("usage: python3 -I tools/sd-compare.py CANDIDATE.png [REFERENCE.png]")
    w, h, cand = read_png(args[0])
    mean, std, rough, colours = stats(w, h, cand)
    blank = std < 10 or colours < 256
    noise = rough > 0.6
    print(f"candidate {args[0]}: {w}x{h} luma mean {mean:.1f} std {std:.1f} roughness {rough:.3f} colours {colours}")
    print(f"not-blank: {'FAIL' if blank else 'ok'} (std >= 10 and >= 256 colours)  "
          f"not-noise: {'FAIL' if noise else 'ok'} (roughness <= 0.6)")
    ok = not blank and not noise
    if len(args) == 2:
        rw, rh, ref = read_png(args[1])
        if (rw, rh) != (w, h):
            sys.exit(f"size differs: {w}x{h} vs {rw}x{rh}")
        mae, psnr = diff(cand, ref)
        bmae, bpsnr = diff(blocks(w, h, cand, 8), blocks(w, h, ref, 8))
        print(f"vs {args[1]}: full-res MAE {mae:.2f} PSNR {psnr:.2f} dB; 8x8-block MAE {bmae:.2f} PSNR {bpsnr:.2f} dB")
        close = bpsnr >= 20 and psnr >= 16
        print(f"match: {'ok' if close else 'FAIL'} (8x8-block PSNR >= 20 dB and full-res PSNR >= 16 dB)")
        ok = ok and close
    print("PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)


main()
