#!/usr/bin/env python3
# Packs a guest test ELF (64- or 32-bit, linked by guest/link.ld or link32.ld) into an NSO
# (https://switchbrew.org/wiki/NSO): each segment LZ4-compressed (raw block format, by the small
# compressor below, written from the LZ4 block format description) and SHA-256-hashed, with the
# compress and hash-check flags set. Original NEXUS tool.
#   mknso.py <in.elf> <out.nso> [--no-compress]
import hashlib, struct, sys

PAGE = 0x1000
def align(v): return (v + PAGE - 1) & ~(PAGE - 1)

def lz4_compress(data):
    """Greedy LZ4 block compressor (hash of 4-byte sequences). Follows the end-of-block rules:
    the last 5 bytes are literals and no match starts within the last 12 bytes."""
    out = bytearray()
    n = len(data)
    table = {}
    i = anchor = 0
    limit = n - 12
    def emit(lit, mlen, off):
        ll = len(lit)
        token = (min(ll, 15) << 4) | (min(mlen - 4, 15) if mlen else 0)
        out.append(token)
        if ll >= 15:
            r = ll - 15
            while r >= 255: out.append(255); r -= 255
            out.append(r)
        out.extend(lit)
        if mlen:
            out.extend(struct.pack("<H", off))
            if mlen - 4 >= 15:
                r = mlen - 4 - 15
                while r >= 255: out.append(255); r -= 255
                out.append(r)
    while i < limit:
        key = data[i:i + 4]
        cand = table.get(key)
        table[key] = i
        if cand is not None and i - cand <= 0xFFFF:
            m = 4
            while i + m < n - 5 and data[cand + m] == data[i + m]: m += 1
            emit(data[anchor:i], m, i - cand)
            i += m
            anchor = i
        else:
            i += 1
    emit(data[anchor:], 0, 0)
    return bytes(out)

def load_segments(path):
    elf = open(path, "rb").read()
    assert elf[:4] == b"\x7fELF"
    is64 = elf[4] == 2
    phoff, = struct.unpack_from("<Q" if is64 else "<I", elf, 0x20 if is64 else 0x1C)
    phentsize, phnum = struct.unpack_from("<HH", elf, 0x36 if is64 else 0x2A)
    loads = []
    for i in range(phnum):
        if is64:
            p_type, p_flags, p_offset, p_vaddr, _, p_filesz, p_memsz, _ = struct.unpack_from("<IIQQQQQQ", elf, phoff + i * phentsize)
        else:
            p_type, p_offset, p_vaddr, _, p_filesz, p_memsz, p_flags, _ = struct.unpack_from("<IIIIIIII", elf, phoff + i * phentsize)
        if p_type == 1: loads.append((p_vaddr, p_offset, p_filesz, p_memsz, p_flags))
    loads.sort()
    assert [l[4] for l in loads] == [5, 4, 6], loads
    segs = []
    for vaddr, off, filesz, memsz, flags in loads:
        data = elf[off:off + filesz]
        if flags == 6:
            segs.append((vaddr, data, align(vaddr + memsz) - (vaddr + len(data))))
        else:
            segs.append((vaddr, data + bytes(align(memsz) - filesz), 0))
    return segs

if __name__ == "__main__":
    segs = load_segments(sys.argv[1])
    compress = "--no-compress" not in sys.argv
    bss = segs[2][2]
    hdr = bytearray(0x100)
    hdr[0:4] = b"NSO0"
    flags = (7 if compress else 0) | 0x38
    struct.pack_into("<I", hdr, 0xC, flags)
    body = bytearray()
    for i, (vaddr, data, _) in enumerate(segs):
        stored = lz4_compress(data) if compress else data
        file_off = 0x100 + len(body)
        body += stored
        struct.pack_into("<III", hdr, 0x10 + 0x10 * i, file_off, vaddr, len(data))
        struct.pack_into("<I", hdr, 0x60 + 4 * i, len(stored))
        hdr[0xA0 + 0x20 * i:0xC0 + 0x20 * i] = hashlib.sha256(data).digest()
    struct.pack_into("<I", hdr, 0x1C, 0x100)  # module name offset (none)
    struct.pack_into("<I", hdr, 0x3C, bss)
    hdr[0x40:0x60] = hashlib.sha256(b"".join(s[1] for s in segs)).digest()
    open(sys.argv[2], "wb").write(bytes(hdr) + bytes(body))
    print("%s: text 0x%x ro 0x%x data 0x%x bss 0x%x, %d -> %d bytes" % (sys.argv[2], len(segs[0][1]), len(segs[1][1]), len(segs[2][1]), bss,
          sum(len(s[1]) for s in segs), len(body)))
