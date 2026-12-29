"""Wrap one FDT in the Android DT table Xiaomi LK reads from a v2 boot image."""
import struct
import sys
from pathlib import Path

MAGIC = 0xD7B7AB1E


def wrap(dtb: bytes) -> bytes:
    if dtb[:4] != bytes.fromhex("d00dfeed"):
        raise SystemExit("not an FDT")
    header_size = 32
    entry_size = 32
    dt_offset = header_size + entry_size
    total = dt_offset + len(dtb)
    header = struct.pack(">8I", MAGIC, total, header_size, entry_size, 1, header_size, 2048, 0)
    entry = struct.pack(">8I", len(dtb), dt_offset, 0, 0, 0, 0, 0, 0)
    return header + entry + dtb


if __name__ == "__main__":
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    dst.write_bytes(wrap(src.read_bytes()))
    print(dst, dst.stat().st_size)
