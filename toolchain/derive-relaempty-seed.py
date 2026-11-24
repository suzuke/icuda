"""Reproduce the four byte edits in the preserved empty RELA seed."""

from pathlib import Path
import sys


def main():
    source, output = map(Path, sys.argv[1:])
    data = bytearray(source.read_bytes())
    # Zero-based offsets and the original and replacement bytes.
    for offset, before, after in [(70, 0x72, 0x61), (1796, 0, 1),
                                  (2180, 0, 1), (2183, 0x70, 0)]:
        if offset >= len(data) or data[offset] != before:
            raise SystemExit(f"{source}: unexpected original byte at offset {offset}")
        data[offset] = after
    output.write_bytes(data)


if __name__ == "__main__":
    main()
