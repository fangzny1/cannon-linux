"""Standalone Android boot image v2 packer for Xiaomi Redmi Note 9 5G (cannon).

Builds a 64 MiB boot.img matching Xiaomi LK's expected layout without requiring
a proprietary stock boot.img template:
  header(2048) | kernel(gzip, padded) | ramdisk(gzip, padded) | DT table | zero pad
"""
import gzip
import hashlib
import pathlib
import struct
import sys

import wrap_dtb

PAGE = 2048
BOOT_SIZE = 67108864
HEADER_SIZE_V2 = 1660
STOCK_RAMDISK_PAD = 1254052

KERNEL_ADDR = 0x40080000
RAMDISK_ADDR = 0x47C80000
TAGS_ADDR = 0x4BC80000
DTB_ADDR = 0x4BC80000
OS_VERSION = 0x1800017A
CMDLINE = b"console=tty0 console=ttyS0,921600n1 bootopt=64S3,32N2,64N2 buildvariant=user"


def pages(n: int) -> int:
    return (n + PAGE - 1) // PAGE


def align(n: int, a: int = PAGE) -> int:
    return (n + a - 1) // a * a


def main() -> None:
    if len(sys.argv) != 5:
        raise SystemExit(
            "Usage: pack_boot_image.py <Image> <cannon-rt.dtb> <initramfs.cpio.gz> <out.img>"
        )
    image, dtb, init, out = sys.argv[1:5]

    raw = pathlib.Path(image).read_bytes()
    gz = pathlib.Path(init).read_bytes()
    if len(gz) > STOCK_RAMDISK_PAD:
        raise SystemExit(
            f"initramfs {len(gz)} > padded ramdisk budget {STOCK_RAMDISK_PAD}"
        )
    ramdisk = gz + b"\0" * (STOCK_RAMDISK_PAD - len(gz))
    kernel = gzip.compress(raw, compresslevel=9, mtime=0)
    wrapped = wrap_dtb.wrap(pathlib.Path(dtb).read_bytes())

    digest = hashlib.sha1()
    for part in (kernel, ramdisk, b"", wrapped):
        digest.update(part)
        digest.update(struct.pack("<I", len(part)))
    img_id = digest.digest().ljust(32, b"\0")

    header = bytearray(PAGE)
    header[0:8] = b"ANDROID!"
    struct.pack_into("<I", header, 8, len(kernel))
    struct.pack_into("<I", header, 12, KERNEL_ADDR)
    struct.pack_into("<I", header, 16, len(ramdisk))
    struct.pack_into("<I", header, 20, RAMDISK_ADDR)
    struct.pack_into("<I", header, 24, 0)  # second_size
    struct.pack_into("<I", header, 28, 0)  # second_addr
    struct.pack_into("<I", header, 32, TAGS_ADDR)
    struct.pack_into("<I", header, 36, PAGE)
    struct.pack_into("<I", header, 40, 2)  # header_version = 2
    struct.pack_into("<I", header, 44, OS_VERSION)
    header[0x40:0x240] = CMDLINE.ljust(512, b"\0")
    header[0x240:0x260] = img_id
    struct.pack_into("<I", header, 0x660, 0)  # recovery_dtbo_size
    struct.pack_into("<Q", header, 0x664, 0)  # recovery_dtbo_offset
    struct.pack_into("<I", header, 0x66C, HEADER_SIZE_V2)
    struct.pack_into("<I", header, 0x670, len(wrapped))
    struct.pack_into("<Q", header, 0x674, DTB_ADDR)

    body = bytes(header)
    body += kernel + b"\0" * (PAGE * pages(len(kernel)) - len(kernel))
    body += ramdisk + b"\0" * (PAGE * pages(len(ramdisk)) - len(ramdisk))
    dt_off = align(len(body))
    body += b"\0" * (dt_off - len(body))
    body += wrapped
    if len(body) > BOOT_SIZE:
        raise SystemExit(f"image too large ({len(body)} > {BOOT_SIZE})")
    body += b"\0" * (BOOT_SIZE - len(body))
    pathlib.Path(out).write_bytes(body)
    print(
        f"packed {out}: kernel_gz={len(kernel)} ramdisk={len(ramdisk)} "
        f"dtb={len(wrapped)} dt_off={dt_off}"
    )


if __name__ == "__main__":
    main()
