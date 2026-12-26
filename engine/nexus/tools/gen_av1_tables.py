#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Makes video/av1_tables.inc: the constant tables of the AV1 specification (a decoder must have these very numbers),
read from the specification's text (github.com/AOMediaCodec/av1-spec, the .md files).

    python3 -I gen_av1_tables.py <folder of av1-spec> > video/av1_tables.inc
"""
import re, sys, os
D = sys.argv[1]
text = {f: open(os.path.join(D, f), encoding="utf-8").read().replace("\\", "") for f in sorted(os.listdir(D)) if re.match(r"\d\d\..*\.md$", f)}
const = {}
for f, s in text.items():
    if f.startswith("03"):
        for m in re.finditer(r"^\| *`([A-Z][A-Z0-9_]*)` *\| *([^|]+?) *\|", s, re.M): const[m[1]] = m[2].replace("<<", "<<")
    if f.startswith("07"):
        for m in re.finditer(r"^\| *([0-9]+) *\| *([A-Z][A-Z0-9_]+)\b", s, re.M): const.setdefault(m[2], m[1])
const.update(RESTORE_NONE="0", RESTORE_WIENER="1", RESTORE_SGRPROJ="2", RESTORE_SWITCHABLE="3", WEDGE_HORIZONTAL="0", WEDGE_VERTICAL="1", WEDGE_OBLIQUE27="2",
             WEDGE_OBLIQUE63="3", WEDGE_OBLIQUE117="4", WEDGE_OBLIQUE153="5", BLOCK_INVALID="22")
def value(e):
    for _ in range(5): e = re.sub(r"[A-Z][A-Z0-9_]*", lambda m: "(" + const[m[0]] + ")", e)
    return eval(re.sub(r"\s+", " ", e.strip()), {"__builtins__": {}})
skip = {"Remap_Lr_Type"}
seen, out = {}, []
for f, s in text.items():
    for m in re.finditer(r"^[ |]*(?:const )?([A-Z][A-Za-z0-9_]*)((?:\s?\[[^\]\n]*\])+)\s*=\s*\{", s, re.M):
        name = m[1]
        if name in seen or name in skip: continue
        depth, i = 1, m.end()
        while depth:
            depth += {"{": 1, "}": -1}.get(s[i], 0); i += 1
        body = re.sub(r"//[^\n]*|/\*.*?\*/", "", s[m.end():i - 1], flags=re.S).replace("|", " ")
        nums, shape = [], []
        dims = [value(d) for d in re.findall(r"\[([^\]]*)\]", m[2])]
        for tok in re.findall(r"(?:-\s*)?\d+(?:\s*\*\s*\d+)?|[A-Z][A-Z0-9_]*(?:\s*\+\s*\d+)?", body): nums.append(value(re.sub(r"-\s+", "-", tok)))
        want = 1
        for d in dims: want *= d
        if len(nums) != want: sys.exit(f"{name}: {len(nums)} numbers, {want} wanted {dims}")
        lo, hi = min(nums), max(nums)
        t = "u8" if lo >= 0 and hi < 256 else "i8" if lo >= -128 and hi < 128 else "u16" if lo >= 0 and hi < 65536 else "i16" if hi < 32768 and lo >= -32768 else "i32"
        if name.endswith("_Cdf"): t = "u16"
        seen[name] = dims
        def lay(v, ds):
            if len(ds) == 1: return "{" + ",".join(map(str, v)) + "}"
            n = len(v) // ds[0]
            return "{" + ",".join(lay(v[k * n:k * n + n], ds[1:]) for k in range(ds[0])) + "}"
        out.append(f"inline constexpr {t} {name}" + "".join(f"[{d}]" for d in dims) + " = " + lay(nums, dims) + ";")
print("// Made by tools/gen_av1_tables.py from the AV1 Bitstream & Decoding Process Specification (the Alliance for Open Media).")
print("\n".join(out))
