#!/usr/bin/env python3
# Packs a guest test ELF (64- or 32-bit, linked by guest/link.ld or link32.ld: text R-X, rodata R--, data+bss RW-, page aligned,
# base 0) into an NRO (layout: https://switchbrew.org/wiki/NRO). Original NEXUS tool.
#   mknro.py <in.elf> <out.nro> [--pattern=<MiB>]   with a RomFS that is no file system but numbers (guest/load_test.c)
import hashlib, struct, sys

PAGE = 0x1000
def align(v): return (v + PAGE - 1) & ~(PAGE - 1)

elf = open(sys.argv[1], "rb").read()
assert elf[:4] == b"\x7fELF" and elf[4] in (1, 2) and elf[5] == 1, "little-endian ELF expected"
is64 = elf[4] == 2  # ELFCLASS64 (AArch64 guests) or ELFCLASS32 (AArch32 guests)
phoff, = struct.unpack_from("<Q" if is64 else "<I", elf, 0x20 if is64 else 0x1C)
phentsize, phnum = struct.unpack_from("<HH", elf, 0x36 if is64 else 0x2A)
loads = []
for i in range(phnum):
    if is64:
        p_type, p_flags, p_offset, p_vaddr, _, p_filesz, p_memsz, _ = struct.unpack_from("<IIQQQQQQ", elf, phoff + i * phentsize)
    else:
        p_type, p_offset, p_vaddr, _, p_filesz, p_memsz, p_flags, _ = struct.unpack_from("<IIIIIIII", elf, phoff + i * phentsize)
    if p_type == 1:
        loads.append((p_vaddr, p_offset, p_filesz, p_memsz, p_flags))
loads.sort()
assert [l[4] for l in loads] == [5, 4, 6], "expected text (R-X), rodata (R--), data (RW-) segments, got %r" % loads
image = bytearray()
segs = []
for vaddr, off, filesz, memsz, flags in loads:
    assert vaddr == len(image), "segment at 0x%x, expected 0x%x" % (vaddr, len(image))
    data = elf[off:off + filesz]
    if flags == 6:
        size = align(filesz)
        bss = align(vaddr + memsz) - (vaddr + size)
        image += data + bytes(size - filesz)
        segs.append((vaddr, size))
    else:
        size = align(memsz)
        image += data + bytes(size - filesz)
        segs.append((vaddr, size))
module_id = hashlib.sha256(bytes(image)).digest()[:32]
hdr = struct.pack("<4sIII", b"NRO0", 0, len(image), 0)
for v, s in segs:
    hdr += struct.pack("<II", v, s)
hdr += struct.pack("<II", bss, 0) + module_id + bytes(0x80 - 0x60)
assert len(hdr) == 0x70
assert image[0x10:0x80] == bytes(0x70), "crt0 must reserve 0x10..0x80 for the NRO header"
image[0x10:0x80] = hdr
for arg in sys.argv[3:]:
    if arg.startswith("--pattern="): # after the program: "ASET", version, then offset and size of icon, control data and RomFS
        n = int(arg[10:]) << 20
        image += struct.pack("<4sIQQQQQQ", b"ASET", 0, 0, 0, 0, 0, 0x38, n)
        image += b"".join(struct.pack("<I", k * 0x9E3779B1 & 0xFFFFFFFF) for k in range(n // 4))
open(sys.argv[2], "wb").write(image)
print("%s: text 0x%x ro 0x%x data 0x%x bss 0x%x" % (sys.argv[2], segs[0][1], segs[1][1], segs[2][1], bss))
