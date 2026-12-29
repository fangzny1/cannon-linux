"""Build a tiny busybox initramfs (cpio newc + gzip) for Xiaomi cannon persistent Linux."""
import gzip
import pathlib
import stat
import sys


def pad4(b: bytes) -> bytes:
    return b + b"\0" * ((4 - len(b) % 4) % 4)


def entry(name: str, ino: int, mode: int, data: bytes = b"", nlink: int = 1) -> bytes:
    name_b = name.encode() + b"\0"
    hdr = (
        "070701"
        + "".join(
            f"{v:08X}"
            for v in (
                ino,
                mode,
                0,
                0,
                nlink,
                0,
                len(data),
                0,
                0,
                0,
                0,
                len(name_b),
                0,
            )
        )
    ).encode()
    body = hdr + name_b
    body += bytes((4 - len(body) % 4) % 4)
    return body + pad4(data)


def main() -> None:
    if len(sys.argv) != 4:
        raise SystemExit(
            "Usage: make_initramfs.py <tools_dir> <init_script> <out.cpio.gz>"
        )
    tools_dir = pathlib.Path(sys.argv[1])
    init_script = pathlib.Path(sys.argv[2])
    out = pathlib.Path(sys.argv[3])

    items = []
    ino = 1
    for d in ("", "bin", "sbin", "dev", "proc", "sys", "tmp", "run", "etc"):
        items.append(entry("." if not d else d, ino, stat.S_IFDIR | 0o755, nlink=2))
        ino += 1

    init_bytes = init_script.read_bytes().replace(b"\r\n", b"\n")
    files = [
        ("bin/busybox", stat.S_IFREG | 0o755, (tools_dir / "busybox").read_bytes()),
        ("bin/wdping", stat.S_IFREG | 0o755, (tools_dir / "wdping").read_bytes()),
        ("init", stat.S_IFREG | 0o755, init_bytes),
    ]
    for extra in ("lm36273on", "rxfile"):
        p = tools_dir / extra
        if p.exists():
            files.append((f"bin/{extra}", stat.S_IFREG | 0o755, p.read_bytes()))

    applets = (
        "sh mount umount mkdir mknod cat ls grep echo sleep dmesg ps kill tr cut "
        "head tail hexdump od test printf lsblk blkid ifconfig ip free uname "
        "reboot seq awk sed chroot basename dirname sync"
    ).split()
    for a in applets:
        files.append((f"bin/{a}", stat.S_IFLNK | 0o777, b"busybox"))

    for name, mode, data in files:
        items.append(entry(name, ino, mode, data))
        ino += 1

    data = b"".join(items) + entry("TRAILER!!!", 0, 0)
    gz = gzip.compress(data, compresslevel=9, mtime=0)
    out.write_bytes(gz)
    print(f"wrote {out} (raw={len(data)} bytes, gz={len(gz)} bytes)")


if __name__ == "__main__":
    main()
