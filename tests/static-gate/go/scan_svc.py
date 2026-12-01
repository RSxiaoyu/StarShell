#!/usr/bin/env python3
"""Report executable sections and svc #0 (0xd4000001) sites of an ELF file.

Go runtime, signal, and thread-creation routines are written with raw `svc #0`
instructions on linux/arm64; counting them is the sanity metric for the
StarShell loader rewrite experiment. Only SHF_EXECINSTR sections are scanned,
and each hit is resolved to a virtual address using its section mapping.

Usage: python scan_svc.py <elf>
"""
import hashlib
import struct
import sys

SVC = b"\x01\x00\x00\xd4"  # arm64 little-endian "svc #0"


def main(path):
    data = open(path, "rb").read()
    if data[:4] != b"\x7fELF":
        sys.exit(f"{path}: not an ELF file")
    if data[4] != 2:
        sys.exit("only ELF64 is supported")
    end = "<" if data[5] == 1 else ">"
    e_shoff, = struct.unpack_from(end + "Q", data, 0x28)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(end + "HHH", data, 0x3A)

    def section(i):
        off = e_shoff + i * e_shentsize
        name, typ, flags = struct.unpack_from(end + "IIQ", data, off)
        addr, offset, size = struct.unpack_from(end + "QQQ", data, off + 0x10)
        return dict(name=name, typ=typ, flags=flags, addr=addr, offset=offset, size=size)

    shstr = section(e_shstrndx)
    strtab = data[shstr["offset"]:shstr["offset"] + shstr["size"]]

    total = 0
    sites = []
    print(path)
    print(f"  sha256 = {hashlib.sha256(data).hexdigest()}")
    print(f"  size   = {len(data)} bytes")
    print("  executable sections (SHF_EXECINSTR):")
    for i in range(e_shnum):
        s = section(i)
        if not s["flags"] & 0x4:  # SHF_EXECINSTR
            continue
        nm = strtab[s["name"]:strtab.find(b"\0", s["name"])].decode("latin1")
        chunk = data[s["offset"]:s["offset"] + s["size"]]
        n = 0
        start = 0
        while (j := chunk.find(SVC, start)) >= 0:
            sites.append(s["addr"] + j)
            start = j + 4
            n += 1
        total += n
        print(f"    {nm:<16} file_off=0x{s['offset']:08x} "
              f"vaddr=0x{s['addr']:x} size=0x{s['size']:x} svc#0={n}")
    print(f"  total svc #0 sites in executable sections = {total}")
    print("  svc #0 vaddrs:")
    for k in range(0, len(sites), 6):
        print("    " + " ".join(f"0x{v:x}" for v in sites[k:k + 6]))
    return total


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: scan_svc.py <elf>")
    main(sys.argv[1])
