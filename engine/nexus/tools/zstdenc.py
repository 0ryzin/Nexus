#!/usr/bin/env python3
# A small Zstandard encoder for NEXUS's test files, written from RFC 8878 together with common/zstd.cpp (so
# a misreading of the RFC could be in both: it does not replace a test with files of other tools). It uses
# every kind of block, literals and table the format has. zbic: the console's variant (common/zstd.h).
# Original NEXUS tool.
import struct

M64 = (1 << 64) - 1
P1, P2, P3, P4, P5 = 0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9, 0x85EBCA77C2B2AE63, 0x27D4EB2F165667C5
def rotl(v, n): return ((v << n) | (v >> (64 - n))) & M64
def xxh64(d):
    rnd = lambda a, v: rotl((a + v * P2) & M64, 31) * P1 & M64
    n, i = len(d), 0
    if n >= 32:
        a = [(P1 + P2) & M64, P2, 0, -P1 & M64]
        while i + 32 <= n:
            a = [rnd(x, v) for x, v in zip(a, struct.unpack_from("<4Q", d, i))]
            i += 32
        h = (rotl(a[0], 1) + rotl(a[1], 7) + rotl(a[2], 12) + rotl(a[3], 18)) & M64
        for x in a: h = ((h ^ rnd(0, x)) * P1 + P4) & M64
    else: h = P5
    h = (h + n) & M64
    while i + 8 <= n: h = (rotl(h ^ rnd(0, struct.unpack_from("<Q", d, i)[0]), 27) * P1 + P4) & M64; i += 8
    if i + 4 <= n: h = (rotl(h ^ (struct.unpack_from("<I", d, i)[0] * P1 & M64), 23) * P2 + P3) & M64; i += 4
    while i < n: h = rotl(h ^ (d[i] * P5 & M64), 11) * P1 & M64; i += 1
    h = (h ^ (h >> 33)) * P2 & M64
    h = (h ^ (h >> 29)) * P3 & M64
    return h ^ (h >> 32)

def backwards(reads):
    """The bytes of a stream that is read from its end: `reads` are (value, bits) in reading order."""
    out, acc, n = bytearray(), 0, 0
    for v, b in reversed(reads):
        acc |= v << n
        n += b
        while n >= 8: out.append(acc & 255); acc >>= 8; n -= 8
    out.append(acc | 1 << n)
    return bytes(out)

LL_BASE = list(range(16)) + [16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536]
LL_BITS = [0] * 16 + [1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]
ML_BASE = list(range(3, 35)) + [35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539]
ML_BITS = [0] * 32 + [1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]
DEFAULT = [([4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1], 6),
           ([1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1], 5),
           ([1, 4, 3, 2, 2, 2, 2, 2, 2] + [1] * 37 + [-1] * 7, 6)]
def code(base, v): return max(i for i, b in enumerate(base) if b <= v)

def fse_table(counts, log):
    size = 1 << log
    sym, nxt, high = [0] * size, {}, size
    for s, c in enumerate(counts):
        if c == -1: high -= 1; sym[high] = s; nxt[s] = 1
        else: nxt[s] = c
    at, step = 0, (size >> 1) + (size >> 3) + 3
    for s, c in enumerate(counts):
        for _ in range(max(c, 0)):
            sym[at] = s
            at = (at + step) % size
            while at >= high: at = (at + step) % size
    assert at == 0
    out = []
    for i in range(size):
        k = nxt[sym[i]]; nxt[sym[i]] += 1
        b = log - (k.bit_length() - 1)
        out.append((sym[i], b, (k << b) - size))
    return out
def fse_find(table, s, then):
    """A state of symbol s that can go on to the state `then` (None: the last one), and the bits for it."""
    if then is None: return max((e[1], i) for i, e in enumerate(table) if e[0] == s)[1], None
    for i, (x, b, base) in enumerate(table):
        if x == s and base <= then < base + (1 << b): return i, (then - base, b)
    raise AssertionError
def normalise(hist, log, low=False):
    size, total = 1 << log, sum(hist)
    c = [0 if not h else -1 if low and h * size < total else max(1, h * size // total) for h in hist]
    while c and c[-1] == 0: c.pop()
    while (rest := size - sum(abs(x) for x in c)) != 0:
        k = max(range(len(c)), key=lambda i: c[i])
        step = rest if rest > 0 else -min(-rest, max(1, c[k] // 2))
        c[k] += step
        assert c[k] > 0
    return c

def write_counts(counts, log, zbic):
    if zbic: return write_counts_zbic(counts, log)
    out, n = log - 5, 4
    left, i = 1 << log, 0
    while left > 0:
        v, i = counts[i] + 1, i + 1
        k = (left + 1).bit_length()
        low = (1 << k) - 1 - (left + 1)
        if v < low: out |= v << n; n += k - 1
        else: out |= (v + low if v >= 1 << (k - 1) else v) << n; n += k
        left -= abs(v - 1)
        if v == 1:
            zeros = 0
            while i < len(counts) and counts[i] == 0: zeros += 1; i += 1
            while zeros >= 3: out |= 3 << n; n += 2; zeros -= 3
            out |= zeros << n; n += 2
    return out.to_bytes((n + 7) // 8, "little")
def write_counts_zbic(counts, log):
    extra = -1 in counts
    if len(counts) == 1: counts = counts + [0]
    sums = [0]
    for c in counts: sums.append(sums[-1] + c + extra)
    last, span = len(counts) - 1, 1
    while span < len(counts): span *= 2
    sums += [sums[-1]] * (span + 1 - len(sums))
    digits = [(last - 1, 52), (log - 5, 8), (sums[-1] - (last + 1 if extra else 0) - 1, 1 << log)]
    def halve(lo, hi):
        if hi - lo < 2: return
        mid = (lo + hi) // 2
        if sums[hi] != sums[lo]: digits.append((sums[mid] - sums[lo], sums[hi] - sums[lo] + 1))
        halve(mid, hi)
        halve(lo, mid)
    halve(0, span)
    # the reader keeps 41 to 48 bits of the number and takes further bytes in as it divides
    v, b = 0, bytearray()
    for d, radix in reversed(digits):
        assert 0 <= d < radix
        while v * radix + d >= 1 << 48: b.append(v & 255); v >>= 8
        v = v * radix + d
        assert not b or v >> 40
    b = bytes(b) + v.to_bytes((v.bit_length() + 7) // 8, "little")
    assert len(b) < 128
    return bytes([len(b) | extra << 7]) + b

class Encoder:
    def __init__(self, zbic=False): self.zbic, self.huf, self.tables, self.used = zbic, None, [None] * 3, set()

    # ---- literals
    def huffman(self, hist):
        while True: # code lengths of at most 11 bits
            heap = sorted((h, [s]) for s, h in enumerate(hist) if h)
            length = {x[1][0]: 0 for x in heap}
            while len(heap) > 1:
                (a, x), (b, y) = heap[0], heap[1]
                for s in x + y: length[s] += 1
                heap = sorted(heap[2:] + [(a + b, x + y)])
            if max(length.values()) <= 11: break
            hist = [(h + 1) // 2 for h in hist]
        log = max(length.values())
        w = [log + 1 - length[s] if s in length else 0 for s in range(max(length) + 1)]
        codes, at = {}, 0
        for k in range(1, log + 1):
            for s, x in enumerate(w):
                if x == k: codes[s] = (at >> (k - 1), log + 1 - k); at += 1 << (k - 1)
        return w, codes
    def weights(self, w, direct):
        w = w[:-1] # (the last one follows)
        if direct and len(w) <= 128:
            self.used.add("weights as they are")
            p = w + [0] * (len(w) % 2)
            return bytes([127 + len(w)]) + bytes(p[i] << 4 | p[i + 1] for i in range(0, len(p), 2))
        self.used.add("weights in FSE")
        hist = [w.count(k) for k in range(max(w) + 1)]
        if sum(1 for h in hist if h) < 2: return None
        log = 6
        counts = normalise(hist, log)
        t = fse_table(counts, log)
        n = len(w)
        states, bits = [None, None], [None] * n
        for i in range(n - 1, -1, -1):
            k = i % 2
            st, b = fse_find(t, w[i], states[k])
            if b is None and t[st][1] == 0: return None
            states[k], bits[i] = st, b
        body = write_counts(counts, log, self.zbic) + backwards([(states[0], log), (states[1], log)] + [b for b in bits if b is not None])
        return bytes([len(body)]) + body if len(body) < 128 else None
    def literals(self, d, kind):
        n = len(d)
        def plain(t, body):
            if n < 32: return bytes([t | n << 3]) + body
            if n < 4096: return struct.pack("<H", t | 1 << 2 | n << 4) + body
            return struct.pack("<I", t | 3 << 2 | n << 4)[:3] + body
        if n and d.count(d[0]) == n: self.used.add("literals: one byte"); return plain(1, d[:1])
        hist = [0] * 256
        for b in d: hist[b] += 1
        if n < 64 or kind == "raw": self.used.add("literals: plain"); return plain(0, d)
        again = self.huf and all(s in self.huf for s, h in enumerate(hist) if h) and kind == "again"
        head = b""
        if not again:
            w, codes = self.huffman(hist)
            head = self.weights(w, kind == "direct") or self.weights(w, True)
            if head is None: self.used.add("literals: plain"); return plain(0, d)
            self.huf = codes
        c = self.huf
        one = n < 1024 and kind != "four"
        if one: body = head + backwards([c[b] for b in d])
        else:
            q = (n + 3) // 4
            s = [backwards([c[b] for b in d[i * q:(i + 1) * q if i < 3 else n]]) for i in range(4)]
            if max(map(len, s[:3])) > 65535: return plain(0, d)
            body = head + struct.pack("<3H", *map(len, s[:3])) + b"".join(s)
        if len(body) >= n or len(body) >= 1 << 18: self.used.add("literals: plain"); return plain(0, d)
        self.used.add("literals: %s, %s" % ("the last table" if again else "Huffman", "one stream" if one else "four streams"))
        t = 3 if again else 2
        size = max(n, len(body))
        f, width, bytes_ = (0 if one else 1, 10, 3) if size < 1024 else (2, 14, 4) if size < 16384 else (3, 18, 5)
        assert not one or f == 0
        return (t | f << 2 | n << 4 | len(body) << (4 + width)).to_bytes(bytes_, "little") + body

    # ---- sequences
    def compressed(self, lit, seqs, lit_kind, seq_kind):
        out = self.literals(lit, lit_kind)
        n = len(seqs)
        out += bytes([n]) if n < 128 else bytes([128 + (n >> 8), n & 255]) if n < 0x7F00 else b"\xff" + struct.pack("<H", n - 0x7F00)
        if not n: return out
        coded = []
        for ll, of, ml in seqs:
            a, b, c = code(LL_BASE, ll), of.bit_length() - 1, code(ML_BASE, ml)
            coded.append(((a, b, c), (ll - LL_BASE[a], LL_BITS[a]), (of - (1 << b), b), (ml - ML_BASE[c], ML_BITS[c])))
        modes, tables, use = 0, b"", []
        for k in range(3):
            hist = [0] * 53
            for s in coded: hist[s[0][k]] += 1
            there = [s for s, h in enumerate(hist) if h]
            old = self.tables[k]
            log = (9, 8, 9)[k]
            if len(there) == 1: mode, t = 1, ([(there[0], 0, 0)], 0); tables += bytes(there)
            elif seq_kind == "again" and old and all(any(e[0] == s for e in old[0]) for s in there): mode, t = 3, old
            elif seq_kind == "default" and max(there) < len(DEFAULT[k][0]): mode, t = 0, (fse_table(*DEFAULT[k]), DEFAULT[k][1])
            else:
                counts = normalise(hist, log, seq_kind == "low")
                mode, t = 2, (fse_table(counts, log), log)
                tables += write_counts(counts, log, self.zbic)
            self.used.add("sequences: " + ("the default table", "one symbol", "a table", "the last table")[mode])
            self.tables[k] = t
            modes |= mode << (6 - 2 * k)
            use.append(t)
        state, steps = [None] * 3, []
        for s in reversed(coded):
            bits = [None] * 3
            for k in range(3): state[k], bits[k] = fse_find(use[k][0], s[0][k], state[k])
            steps.append((s, bits))
        reads = [(state[k], use[k][1]) for k in range(3)]
        for s, bits in reversed(steps):
            reads += [s[2], s[3], s[1]]
            if bits[0] is not None: reads += [bits[0], bits[2], bits[1]]
        return out + bytes([modes]) + tables + backwards(reads)

LIT = ["huffman", "again", "direct", "four", "raw"]
SEQ = ["table", "again", "default", "low"]
def compress(d, zbic=False, window_log=None, block=1 << 17, checksum=True, size=True, start=0, used=None):
    """One frame. window_log: a window descriptor (none: the frame is one segment). start: which kinds of
    literals and tables the first block takes; the next ones go through them all."""
    e = Encoder(zbic)
    if window_log is None: assert size
    n = len(d)
    f = 0 if n < 256 else 1 if n < 65792 else 2
    head = struct.pack("<I", 0x4349425A if zbic else 0xFD2FB528)
    if size and window_log is not None and f == 0: f = 2
    head += bytes([(f << 6 if size else 0) | (window_log is None) << 5 | checksum << 2])
    if window_log is not None: head += bytes([(window_log - 10) << 3])
    if size: head += (n - 256 if f == 1 else n).to_bytes(1 << f, "little")
    window = n if window_log is None else 1 << window_log
    out, where, rep, at, k = [head], {}, [1, 4, 8], 0, start
    block = min(block, max(window, 1))
    while at < n or n == 0:
        end = min(n, at + block)
        last = end == n
        c = d[at:end]
        if len(c) > 1 and c.count(c[0]) == len(c):
            e.used.add("block: one byte")
            out.append(((last | 1 << 1 | len(c) << 3).to_bytes(3, "little")) + c[:1])
            at = end
            if last: break
            continue
        seqs, lit, i, from_, before = [], bytearray(), at, at, list(rep)
        saved = e.huf, list(e.tables)
        while i < end:
            best = None
            if i + 4 <= end:
                ll = i - from_
                tries = [(rep[0], 1), (rep[1], 2), (rep[2], 3)] if ll else [(rep[1], 1), (rep[2], 2), (rep[0] - 1, 3)]
                p = where.get(d[i:i + 4])
                if p is not None: tries.append((i - p, i - p + 3))
                for off, v in tries:
                    if off <= 0 or off > min(i, window): continue
                    m = 0
                    while i + m < end and d[i + m] == d[i + m - off]: m += 1
                    if m >= 3 and (best is None or m > best[0] + (v > 3)): best = (m, v, off)
                where[d[i:i + 4]] = i
            if best is None: i += 1; continue
            m, v, off = best
            ll = i - from_
            seqs.append((ll, v, m))
            lit += d[from_:i]
            if v > 3: rep = [off, rep[0], rep[1]]
            else:
                w = v + (ll == 0)
                if w == 2: rep = [off, rep[0], rep[2]]
                elif w > 2: rep = [off, rep[0], rep[1]]
            for j in range(i + 1, min(i + m, end - 4), 7): where[d[j:j + 4]] = j
            i += m
            from_ = i
        lit += d[from_:end]
        body = e.compressed(bytes(lit), seqs, LIT[k % len(LIT)], SEQ[k % len(SEQ)])
        k += 1
        if len(body) < len(c): out.append((last | 2 << 1 | len(body) << 3).to_bytes(3, "little") + body); e.used.add("block: compressed")
        else: out.append((last | len(c) << 3).to_bytes(3, "little") + c); e.used.add("block: plain"); rep = before; e.huf, e.tables = saved
        at = end
        if last: break
    if checksum: out.append(struct.pack("<I", xxh64(d) & 0xFFFFFFFF))
    if used is not None: used |= e.used
    return b"".join(out)

def samples(rng):
    """(name, data): text, numbers, runs, noise, nothing."""
    words = [bytes(rng.randrange(97, 123) for _ in range(rng.randrange(2, 11))) for _ in range(400)]
    text = b" ".join(words[min(int(rng.expovariate(0.02)), 399)] for _ in range(60000))
    yield "text", text
    yield "numbers", b"".join(struct.pack("<If", i * 3, i / 7) for i in range(20000))
    yield "runs", b"".join(bytes([rng.randrange(256)]) * rng.randrange(1, 3000) for _ in range(150)) + bytes(300000)
    yield "noise", bytes(rng.randrange(256) for _ in range(150000)) + text[:5000]
    yield "patterns", b"".join(words[i % 400][:1 + i % 9] * (3 + i % 70) for i in range(3000))
    yield "short", b"abcabcabcabcabcabcabcabc"
    yield "one", b"x"
    yield "none", b""
