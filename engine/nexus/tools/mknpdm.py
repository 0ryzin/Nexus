#!/usr/bin/env python3
# Writes a main.npdm (https://switchbrew.org/wiki/NPDM) for NEXUS guest tests: META, an ACID with
# the same capabilities (NEXUS does not verify the signature, which is zero) and an ACI0 with
# ThreadInfo, EnableSystemCalls and HandleTableSize kernel capability descriptors and the given
# service access list. Original NEXUS tool.
#   mknpdm.py <out.npdm> [--32] [--svcs 0x01-0x80] [--priority 44] [--core 0] [--stack 0x100000] [--services sm:,csrng]
import argparse, struct

ap = argparse.ArgumentParser()
ap.add_argument("out")
ap.add_argument("--32", dest="is32", action="store_true")
ap.add_argument("--space", type=int, default=-1) # 1: 36 bits, 2: 32 bits without the alias region (default: 39 or 32 bits)
ap.add_argument("--svcs", default="0x01-0x80")
ap.add_argument("--priority", type=int, default=44)
ap.add_argument("--core", type=int, default=0)
ap.add_argument("--stack", type=lambda v: int(v, 0), default=0x100000)
ap.add_argument("--services", default="")
ap.add_argument("--system-resource", type=lambda v: int(v, 0), default=0)
ap.add_argument("--program-id", type=lambda v: int(v, 0), default=0x0100000000001000)
a = ap.parse_args()

svcs = set()
for part in a.svcs.split(","):
    lo, _, hi = part.partition("-")
    svcs.update(range(int(lo, 0), int(hi or lo, 0) + 1))
kc = []
kc.append(0b0111 | (63 << 4) | (24 << 10) | (0 << 16) | ((5 if a.program_id >> 56 == 4 else 3) << 24))  # ThreadInfo: priorities 24..63, cores 0..3 (Switch 2: 0..5)
for index in range(8):
    mask = sum(1 << (s - 24 * index) for s in svcs if 24 * index <= s < 24 * index + 24)
    if mask: kc.append(0b01111 | (mask << 5) | (index << 29))
kc.append(0x7FFF | (256 << 16))  # HandleTableSize 256
kcb = b"".join(struct.pack("<I", d) for d in kc)
sac = b""
for name in filter(None, a.services.split(",")):
    sac += bytes([len(name) - 1]) + name.encode()

def block(magic, header_size, extra_hdr):
    fac = bytes(0x1C) if magic == b"ACI0" else bytes(0x2C)
    off = header_size
    body = fac + sac + kcb
    h = bytearray(header_size)
    h[0:4] = magic
    h[0x10:0x18] = struct.pack("<Q", a.program_id)
    extra_hdr(h)
    fac_off, sac_off = off, off + len(fac)
    kc_off = sac_off + len(sac)
    base = 0x20 if magic == b"ACI0" else 0x220
    struct.pack_into("<IIIIII", h, base, fac_off, len(fac), sac_off, len(sac), kc_off, len(kcb))
    return bytes(h) + body

aci = block(b"ACI0", 0x40, lambda h: None)
def acid_hdr(h):
    h[0:0x200] = bytes(0x200)  # signature and public key: zero
    h[0x200:0x204] = b"ACID"
    struct.pack_into("<QQ", h, 0x210, a.program_id, a.program_id)
acid = bytearray(block(b"ACID", 0x240, acid_hdr))
acid[0:4] = bytes(4)
acid[0x200:0x204] = b"ACID"
struct.pack_into("<I", acid, 0x204, len(acid) - 0x100)
meta = bytearray(0x80)
meta[0:4] = b"META"
meta[0xC] = (0 if a.is32 else 1) | ((a.space if a.space >= 0 else 0 if a.is32 else 3) << 1)
meta[0xE] = a.priority
meta[0xF] = a.core
struct.pack_into("<I", meta, 0x14, a.system_resource)
struct.pack_into("<I", meta, 0x1C, a.stack)
meta[0x20:0x20 + len(b"nexus-test")] = b"nexus-test"
acid_off = 0x80
aci_off = (acid_off + len(acid) + 15) & ~15
struct.pack_into("<IIII", meta, 0x70, aci_off, len(aci), acid_off, len(acid))
out = bytes(meta) + bytes(acid) + bytes(aci_off - acid_off - len(acid)) + aci
open(a.out, "wb").write(out)
print("%s: %d bytes, %d SVCs, %d kernel capability words" % (a.out, len(out), len(svcs), len(kc)))
