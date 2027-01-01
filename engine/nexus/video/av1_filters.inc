// SPDX-License-Identifier: GPL-3.0-or-later
// What is done to an AV1 picture after its blocks are together, in rows of blocks that helpers share, and film grain.
// Included by av1.cpp. Original NEXUS code.

// Three stages that follow the reading of the picture and one another, each by rows of 64 lines and on a thread of its own:
//  - deblocking a row waits until the row of blocks below is put together, which predicts from this row's last lines as they were;
//  - CDEF of a row looks at lines of the next one, deblocked;
//  - restoration goes by stripes that begin 8 lines earlier, and after it other pictures may read those lines.
template <class P> class Filters {
public:
    explicit Filters(Job& j) : j_(j), h_(j.h), s_(j.s), d_(DspFor(j.s.bit_depth)), planes_(j.s.mono ? 1 : 3), rows_((j.h.mi_rows + 15) >> 4) {}
    void Deblocking() {
        const bool on = h_.lf_level[0] || h_.lf_level[1];
        if (on) Levels();
        for (int r = 0; r < rows_; ++r) {
            j_.parsed.Wait(std::min((r + 1) * 16 + 1, h_.mi_rows));
            if (j_.bad) return;
            if (on) for (int p = 0; p < planes_; ++p) { Edges(p, 0, r * 16); Edges(p, 1, r * 16); }
            j_.deblocked.Set(r + 1);
            if (j_.cur_is_final) j_.f->Finished(r + 1 == rows_ ? INT_MAX : (r + 1) * 64 - 8);
        }
    }
    void Cdefs() {
        for (int r = 0; r < rows_; ++r) {
            j_.deblocked.Wait(std::min(r + 2, rows_));
            if (j_.bad) return;
            CdefRow(r * 16);
            j_.cdefed.Set(r + 1);
            if (j_.cdef_is_final) j_.f->Finished(r + 1 == rows_ ? INT_MAX : (r + 1) * 64);
        }
    }
    void Rest() {
        const int stripes = (h_.h + 8 + 63) / 64;
        const bool cdef = CdefOn();
        for (int n = 0; n < stripes; ++n) {
            if (cdef) j_.cdefed.Wait(std::min(n + 1, rows_));
            j_.deblocked.Wait(std::min(n + 2, rows_));
            if (j_.bad) return;
            for (int p = 0; p < planes_; ++p) Stripe(p, n);
            j_.f->Finished(n + 1 == stripes ? INT_MAX : (n + 1) * 64 - 8);
        }
    }
    // All of it on one thread, row by row: what one stage leaves is still near when the next one takes it.
    void Together() {
        const bool on = h_.lf_level[0] || h_.lf_level[1], cdef = CdefOn(), rest = !j_.cur_is_final && !j_.cdef_is_final;
        if (on) Levels();
        const int stripes = (h_.h + 8 + 63) / 64;
        int c = 0, n = 0;
        for (int r = 0; r < rows_; ++r) {
            j_.parsed.Wait(std::min((r + 1) * 16 + 1, h_.mi_rows));
            if (j_.bad) return;
            if (on) for (int p = 0; p < planes_; ++p) { Edges(p, 0, r * 16); Edges(p, 1, r * 16); }
            const bool end = r + 1 == rows_;
            if (j_.cur_is_final) { j_.f->Finished(end ? INT_MAX : (r + 1) * 64 - 8); continue; }
            for (const int to = end ? rows_ : r; cdef && c < to; ++c) { CdefRow(c * 16); if (j_.cdef_is_final) j_.f->Finished(c + 1 == rows_ ? INT_MAX : (c + 1) * 64); }
            for (const int to = end ? stripes : r; rest && n < to; ++n) { for (int p = 0; p < planes_; ++p) Stripe(p, n); j_.f->Finished(n + 1 == stripes ? INT_MAX : (n + 1) * 64 - 8); }
        }
    }
    static bool CdefOn(const Header& h, const Sequence& s) {
        if (h.coded_lossless || h.intrabc || !s.cdef) return false;
        if (h.cdef_bits) return true;
        return h.cdef_y[0][0] || h.cdef_y[0][1] || h.cdef_uv[0][0] || h.cdef_uv[0][1];
    }

private:
    bool CdefOn() const { return CdefOn(h_, s_); }
    int Sx(int p) const { return p ? s_.sx : 0; }
    int Sy(int p) const { return p ? s_.sy : 0; }
    const Block& At(int r, int c) const { return *j_.blocks[static_cast<size_t>(r) * static_cast<size_t>(j_.stride4) + static_cast<size_t>(c)]; }
    static P* In(const Buffer& b, int x, int y) { return reinterpret_cast<P*>(b.at) + y * b.stride + x; }

    // ---- deblocking (7.14) ----
    int LevelOf(int segment, int ref, int kind, int i, int delta) const {
        int v = Clip3(0, 63, delta + h_.lf_level[i]);
        if (h_.seg_enabled && h_.seg.on[segment][SEG_ALT_LF + i]) v = Clip3(0, 63, v + h_.seg.data[segment][SEG_ALT_LF + i]);
        if (h_.lf_deltas) {
            const int sh = v >> 5;
            v += h_.deltas.ref[ref] * (1 << sh);
            if (ref != INTRA_FRAME) v += h_.deltas.mode[kind] * (1 << sh);
            v = Clip3(0, 63, v);
        }
        return v;
    }
    void Levels() {
        for (int g = 0; g < 8; ++g) for (int r = 0; r < 8; ++r) for (int k = 0; k < 2; ++k) for (int i = 0; i < 4; ++i) level_[g][r][k][i] = static_cast<u8>(LevelOf(g, r, k, i, 0));
    }
    int Level(const Block& b, int i) const {
        const int kind = b.y_mode >= NEARESTMV && b.y_mode != GLOBALMV && b.y_mode != GLOBAL_GLOBALMV;
        if (!h_.delta_lf) return level_[b.segment][b.ref[0]][kind][i];
        return LevelOf(b.segment, b.ref[0], kind, i, b.delta_lf[h_.delta_lf_multi ? i : 0]);
    }
    void Edges(int p, int pass, int row0) {
        if (p && !h_.lf_level[1 + p]) return;
        if (!p && !h_.lf_level[pass]) { if (!h_.seg_enabled && !h_.delta_lf && !h_.lf_deltas) return; }
        const int sx = Sx(p), sy = Sy(p), i = p ? p + 1 : pass;
        const Buffer& buf = j_.cur[p];
        const ptrdiff_t st = buf.stride;
        struct Run { int x = 0, count = 0, taps = 0, lvl = 0, limit = 0; }; // edges beside each other that are filtered alike: together
        thread_local std::vector<Run> above, stand;
        above.clear();
        stand.clear();
        for (int r = row0; r < std::min(row0 + 16, h_.mi_rows); r += 1 << sy) {
            if (r * 4 >= h_.h || (pass && !r)) continue;
            const int row = r | sy;
            const u8* const tx = &j_.tx[p][static_cast<size_t>(row >> sy) * static_cast<size_t>(j_.stride4)];
            Run run;
            const int y = (r * 4) >> sy;
            const auto one = [&](const Run& e, int at, int count) { d_.deblock(In(buf, e.x, at), pass ? st : 1, pass ? 1 : st, count, e.taps, e.limit, 2 * (e.lvl + 2) + e.limit, e.lvl >> 4, s_.bit_depth); };
            const auto filter = [&] {
                if (run.count) { if (pass) one(run, y, run.count); else stand.push_back(run); }
                run.count = 0;
            };
            for (int c = 0, next; c < h_.mi_cols; c = next) {
                if (c * 4 >= h_.w) break;
                const int col = c | sx, x = (c * 4) >> sx, t = tx[col >> sx];
                const int size = pass ? Tx_Height[t] : Tx_Width[t];
                // (no edge within a transform: on to its end)
                const int wide = pass ? Tx_Width[t] : size;
                next = c + (x & (wide - 1) ? 1 : wide >> 2) * (1 << sx);
                if ((pass ? y : x) & (size - 1) || (!pass && !c)) continue;
                if (pass) next = c + (1 << sx);
                const Block& b = At(row, col);
                const int pr = pass ? row - (1 << sy) : row, pc = pass ? col : col - (1 << sx);
                const Block& q = At(pr, pc);
                if (b.skip && b.is_inter && b.ref[0] > INTRA_FRAME && &b == &q) continue; // inside a block without a residual
                if (b.skip && b.ref[0] > INTRA_FRAME) {
                    const int ps = SubSize(b.size, sx, sy);
                    if ((pass ? y : x) & ((pass ? H4x4(ps) : W4x4(ps)) * 4 - 1)) continue;
                }
                const int before = j_.tx[p][static_cast<size_t>(pr >> sy) * static_cast<size_t>(j_.stride4) + static_cast<size_t>(pc >> sx)];
                int lvl = Level(b, i);
                if (!lvl) lvl = Level(q, i);
                if (!lvl) continue;
                const int n = std::min<int>(size, pass ? Tx_Height[before] : Tx_Width[before]);
                const int taps = n == 4 ? 4 : p ? 6 : n == 8 ? 8 : 14;
                const int sh = h_.sharpness > 4 ? 2 : h_.sharpness > 0;
                const int limit = h_.sharpness ? Clip3(1, 9 - h_.sharpness, lvl >> sh) : std::max(1, lvl >> sh);
                if (!pass || run.count == 64 || run.x + run.count != x || run.taps != taps || run.lvl != lvl) filter();
                if (!run.count) run = {x, 0, taps, lvl, limit};
                run.count += 4;
            }
            filter();
            if (pass) continue;
            // Edges that stand: those of two rows of places together, where they are alike. In each row they go from left to right.
            const bool second = (r - row0) >> sy & 1;
            if (!second && r + (1 << sy) < std::min(row0 + 16, h_.mi_rows) && (r + (1 << sy)) * 4 < h_.h) { std::swap(stand, above); stand.clear(); continue; }
            if (!second) above.clear();
            const int lift = second ? 4 : 0;
            size_t a = 0, b = 0;
            while (a < above.size() || b < stand.size()) {
                if (b == stand.size() || (a < above.size() && above[a].x < stand[b].x)) one(above[a], y - lift, 4), ++a;
                else if (a == above.size() || stand[b].x < above[a].x) one(stand[b], y, 4), ++b;
                else if (above[a].taps == stand[b].taps && above[a].lvl == stand[b].lvl) one(above[a], y - lift, 8), ++a, ++b;
                else one(above[a], y - lift, 4), one(stand[b], y, 4), ++a, ++b;
            }
            above.clear();
            stand.clear();
        }
    }
    static int W4x4(int s) { return Num_4x4_Blocks_Wide[s]; }
    static int H4x4(int s) { return Num_4x4_Blocks_High[s]; }

    // ---- CDEF (7.15): a row of 64x64 blocks, from `cur` to `cdef` ----
    void CdefRow(int row0) {
        const int bits = s_.bit_depth, up = bits - 8;
        for (int p = 0; p < planes_; ++p) { // what is not filtered stays
            const int y0 = (row0 * 4) >> Sy(p), y1 = std::min((row0 + 16) * 4, h_.mi_rows * 4) >> Sy(p), w = (h_.mi_cols * 4) >> Sx(p);
            for (int y = y0; y < y1; ++y) std::memcpy(In(j_.cdef[p], 0, y), In(j_.cur[p], 0, y), static_cast<size_t>(w) * sizeof(P));
        }
        for (int c0 = 0; c0 < h_.mi_cols; c0 += 16) {
            const int idx = j_.cdef_idx[static_cast<size_t>(row0 >> 4) * static_cast<size_t>((h_.mi_cols + 15) >> 4) + static_cast<size_t>(c0 >> 4)];
            if (idx < 0) continue;
            const int ypri = h_.cdef_y[idx][0] << up, ysec = h_.cdef_y[idx][1] << up, cpri = h_.cdef_uv[idx][0] << up, csec = h_.cdef_uv[idx][1] << up;
            const bool luma = ypri || ysec, chroma = planes_ > 1 && (cpri || csec);
            if (!luma && !chroma) continue;
            // which blocks, and how; those with all of their neighbours in the picture apart from the others
            CdefPlace inside[2][64], edge[2][64];
            int insides[2] = {}, edges[2] = {};
            const int sx = Sx(1), sy = Sy(1), last_r = h_.mi_rows - 2, last_c = h_.mi_cols - 2;
            const bool fast = d_.cdef_inside != nullptr, fast_chroma = fast && sx && sy, direction = ypri || (chroma && cpri);
            for (int r = row0; r < std::min(row0 + 16, h_.mi_rows); r += 2) {
                const Block* const* const b0 = &j_.blocks[static_cast<size_t>(r) * static_cast<size_t>(j_.stride4)];
                const Block* const* const b1 = b0 + j_.stride4;
                for (int c = c0; c < std::min(c0 + 16, h_.mi_cols); c += 2) {
                    if (b0[c]->skip && b1[c]->skip && b0[c + 1]->skip && b1[c + 1]->skip) continue;
                    u32 var = 0;
                    const int dir = direction ? d_.direction(In(j_.cur[0], c * 4, r * 4), j_.cur[0].stride, bits, &var) : 0;
                    const bool in = r && c && r < last_r && c < last_c;
                    if (luma) {
                        const int v = var >> 6 ? std::min(FloorLog2(var >> 6), 12) : 0, pri = var ? (ypri * (4 + v) + 8) >> 4 : 0;
                        (fast && in ? inside[0][insides[0]++] : edge[0][edges[0]++]) = CdefPlace{static_cast<u16>(c * 4), static_cast<u16>(r * 4), static_cast<u8>(ypri ? dir : 0), static_cast<u8>(pri)};
                    }
                    if (chroma) (fast_chroma && in ? inside[1][insides[1]++] : edge[1][edges[1]++]) = CdefPlace{static_cast<u16>((c * 4) >> sx), static_cast<u16>((r * 4) >> sy), static_cast<u8>(cpri ? Cdef_Uv_Dir[sx][sy][dir] : 0), static_cast<u8>(cpri)};
                }
            }
            const int damping = h_.cdef_damping + up;
            if (insides[0]) d_.cdef_inside(j_.cur[0].at, nullptr, j_.cur[0].stride, j_.cdef[0].at, nullptr, j_.cdef[0].stride, inside[0], insides[0], ysec, damping);
            if (insides[1]) d_.cdef_inside(j_.cur[1].at, j_.cur[2].at, j_.cur[1].stride, j_.cdef[1].at, j_.cdef[2].at, j_.cdef[1].stride, inside[1], insides[1], csec, damping - 1);
            for (int p = 0; p < planes_; ++p) {
                const int uv = p > 0, n = edges[uv], psx = Sx(p), psy = Sy(p), x0 = (c0 * 4) >> psx, y0 = (row0 * 4) >> psy;
                if (!n) continue;
                u16 src[(64 + 6) * kS];
                Around(p, x0, y0, 64 >> psx, 64 >> psy, src);
                for (int i = 0; i < n; ++i) {
                    const CdefPlace& e = edge[uv][i];
                    d_.cdef(src + (e.y - y0 + 3) * kS + 3 + e.x - x0, kS, In(j_.cdef[p], e.x, e.y), j_.cdef[p].stride, 8 >> psx, 8 >> psy, e.pri, uv ? csec : ysec, damping - uv, e.dir, bits);
                }
            }
        }
    }
    static constexpr int kS = 64 + 16;
    void Around(int p, int x0, int y0, int w, int h, u16* o) { // a block with three samples on each side, what is outside of the picture marked
        const int pw = (h_.mi_cols * 4) >> Sx(p), ph = (h_.mi_rows * 4) >> Sy(p);
        for (int y = -3; y < h + 3; ++y) {
            u16* const q = o + (y + 3) * kS;
            const int yy = y0 + y;
            if (yy < 0 || yy >= ph) { std::fill(q, q + w + 6, kCdefAway); continue; }
            const P* const s = In(j_.cur[p], x0 - 3, yy);
            const int from = std::max(0, 3 - x0), to = std::min(w + 6, pw - x0 + 3);
            for (int x = 0; x < from; ++x) q[x] = kCdefAway;
            for (int x = from; x < to; ++x) q[x] = s[x];
            for (int x = std::max(to, 0); x < w + 6; ++x) q[x] = kCdefAway;
        }
    }

    // ---- enlarging and restoration (7.16, 7.17), stripe by stripe, into the finished picture ----
    void Enlarge(int p, const Buffer& b, int y, u16* o) { // one row
        const int sx = Sx(p), dw = (h_.w + sx) >> sx, uw = (h_.up_w + sx) >> sx;
        const P* const s = In(b, 0, y);
        const int step = ((dw << 14) + uw / 2) / uw, err = uw * step - (dw << 14);
        int at = (-((uw - dw) << 13) + uw / 2) / uw + 128 - err / 2;
        at &= 16383;
        const int last = ((h_.mi_cols * 4) >> sx) - 1, max = (1 << s_.bit_depth) - 1;
        for (int x = 0; x < uw; ++x) {
            const int q = -(1 << 14) + at + x * step, px = q >> 14, k = (q & 16383) >> 8;
            int v = 64;
            for (int t = 0; t < 8; ++t) v += s[Clip3(0, last, px + t - 3)] * Upscale_Filter[k][t];
            o[x] = static_cast<u16>(Clip3(0, max, v >> 7));
        }
    }
    void Stripe(int p, int n) {
        const int sx = Sx(p), sy = Sy(p), pw = (h_.up_w + sx) >> sx, ph = (h_.h + sy) >> sy, start = (-8 + n * 64) >> sy, end = start + (64 >> sy) - 1;
        const int y0 = std::max(0, start), y1 = std::min(ph - 1, end);
        if (y0 > y1) return;
        const Buffer& after = CdefOn() ? j_.cdef[p] : j_.cur[p];
        Buffer& to = j_.f->plane[p];
        if (!h_.lr_type[p]) {
            if (!h_.superres) { for (int y = y0; y <= y1; ++y) std::memcpy(In(to, 0, y), In(after, 0, y), static_cast<size_t>(pw) * sizeof(P)); return; }
            std::vector<u16> row(static_cast<size_t>(pw));
            for (int y = y0; y <= y1; ++y) { Enlarge(p, after, y, row.data()); P* const o = In(to, 0, y); for (int x = 0; x < pw; ++x) o[x] = static_cast<P>(row[static_cast<size_t>(x)]); }
            return;
        }
        const int size = h_.lr_size[p], rows = j_.unit_rows[p], cols = j_.unit_cols[p];
        // (a stripe lies in one row of units: those are 64 rows or a multiple high, with the same 8 rows taken off)
        const int ur = std::min(rows - 1, (y0 + (8 >> sy)) / size);
        // the stripe with three rows above and below (there: before CDEF, and only two different ones) and three samples at the sides,
        // where a unit is restored
        const ptrdiff_t st = pw + 16;
        if (words_.size() < static_cast<size_t>(st) * 72) words_.resize(static_cast<size_t>(st) * 72);
        u16* const s = words_.data() + 3 * st + 8;
        bool made = false; // (enlarged: all of the stripe at once)
        for (int k = 0; k < cols; ++k) {
            const int x0 = k * size, x1 = k == cols - 1 ? pw : x0 + size;
            const Lr& u = j_.units[p][static_cast<size_t>(ur * cols + k)];
            P* const o = In(to, x0, y0);
            if (!u.type && !h_.superres) { for (int y = 0; y <= y1 - y0; ++y) std::memcpy(o + y * to.stride, In(after, x0, y0 + y), static_cast<size_t>(x1 - x0) * sizeof(P)); continue; }
            if (!made) {
                made = h_.superres;
                const int from = std::max(0, x0 - 4), end_x = std::min(pw, x1 + 4);
                for (int y = y0 - 3; y <= y1 + 3; ++y) {
                    int yy = Clip3(0, ph - 1, y);
                    const Buffer* b = &after;
                    if (yy < start) { yy = std::max(start - 2, yy); b = &j_.cur[p]; }
                    else if (yy > end) { yy = std::min(end + 2, yy); b = &j_.cur[p]; }
                    u16* const q = s + (y - y0) * st;
                    if (h_.superres) Enlarge(p, *b, yy, q);
                    else d_.words(In(*b, from, yy), q + from, end_x - from);
                    if (h_.superres || !from) for (int x = 1; x <= 4; ++x) q[-x] = q[0];
                    if (h_.superres || end_x == pw) for (int x = 1; x <= 4; ++x) q[pw - 1 + x] = q[pw - 1];
                }
            }
            if (!u.type) { for (int y = 0; y <= y1 - y0; ++y) for (int x = 0; x < x1 - x0; ++x) o[y * to.stride + x] = static_cast<P>(s[y * st + x0 + x]); continue; }
            // the self guided filter looks at rows by their number within the stripe
            d_.restore(s + x0, st, o, to.stride, x1 - x0, y1 - y0 + 1, u, s_.bit_depth);
        }
    }

    std::vector<u16> words_; // of a stripe
    Job& j_;
    const Header& h_;
    const Sequence& s_;
    const Dsp& d_;
    const int planes_, rows_;
    u8 level_[8][8][2][4] = {};
};

// ---- film grain (7.18.3): a copy of the picture with noise ----
template <class P> void AddGrain(const Frame& f, const Grain& g, std::vector<u8>& out, Av1Picture& pic) {
    const int bits = f.bits, w = f.up_w, h = f.h, sx = f.sx, sy = f.sy, planes = f.planes, up = bits - 8, center = 128 << up, lo = -center, hi = (256 << up) - 1 - center;
    u32 reg = static_cast<u32>(g.seed);
    const auto random = [&](int n) { const u32 b = (reg ^ reg >> 1 ^ reg >> 3 ^ reg >> 12) & 1; reg = reg >> 1 | b << 15; return static_cast<int>(reg >> (16 - n) & ((1u << n) - 1)); };
    const auto round = [](int v, int n) { return n ? (v + (1 << (n - 1))) >> n : v; };
    static thread_local int grain[3][73][82];
    std::memset(grain, 0, sizeof grain);
    const int sh = 12 - bits + g.scale_shift;
    for (auto& r : grain[0]) for (int& v : r) v = g.ny ? round(Gaussian_Sequence[random(11)], sh) : 0;
    for (int y = 3; y < 73; ++y)
        for (int x = 3; x < 79; ++x) {
            int s = 0, k = 0;
            for (int dy = -g.lag; dy <= 0; ++dy) for (int dx = -g.lag; dx <= g.lag && (dy || dx); ++dx) s += grain[0][y + dy][x + dx] * g.ay[k++];
            grain[0][y][x] = Clip3(lo, hi, grain[0][y][x] + round(s, g.ar_shift));
        }
    const int cw = sx ? 44 : 82, ch = sy ? 38 : 73;
    for (int p = 1; p < planes; ++p) {
        reg = static_cast<u32>(g.seed) ^ (p == 1 ? 0xb524u : 0x49d8u);
        const bool any = (p == 1 ? g.ncb : g.ncr) || g.from_luma;
        const i16* const a = p == 1 ? g.acb : g.acr;
        for (int y = 0; y < ch; ++y) for (int x = 0; x < cw; ++x) grain[p][y][x] = any ? round(Gaussian_Sequence[random(11)], sh) : 0;
        for (int y = 3; y < ch; ++y)
            for (int x = 3; x < cw - 3; ++x) {
                int s = 0, k = 0;
                for (int dy = -g.lag; dy <= 0; ++dy) for (int dx = -g.lag; dx <= g.lag && (dy || dx); ++dx) s += grain[p][y + dy][x + dx] * a[k++];
                if (g.ny) {
                    int l = 0;
                    for (int i = 0; i <= sy; ++i) for (int j = 0; j <= sx; ++j) l += grain[0][((y - 3) << sy) + 3 + i][((x - 3) << sx) + 3 + j];
                    s += round(l, sx + sy) * a[k];
                }
                grain[p][y][x] = Clip3(lo, hi, grain[p][y][x] + round(s, g.ar_shift));
            }
    }
    u8 lut[3][257];
    for (int p = 0; p < planes; ++p) {
        const int n = !p || g.from_luma ? g.ny : p == 1 ? g.ncb : g.ncr;
        const u8(*const pt)[2] = !p || g.from_luma ? g.y : p == 1 ? g.cb : g.cr;
        std::memset(lut[p], 0, sizeof lut[p]);
        if (!n) continue;
        std::memset(lut[p], pt[0][1], pt[0][0]);
        for (int i = 0; i + 1 < n; ++i) {
            const int dy = pt[i + 1][1] - pt[i][1], dx = pt[i + 1][0] - pt[i][0];
            if (dx <= 0) continue;
            const int d = dy * ((65536 + (dx >> 1)) / dx);
            for (int x = 0; x < dx; ++x) lut[p][pt[i][0] + x] = static_cast<u8>(pt[i][1] + ((x * d + 32768) >> 16));
        }
        for (int x = pt[n - 1][0]; x < 257; ++x) lut[p][x] = pt[n - 1][1];
    }
    const auto scale = [&](int p, int v) {
        const int x = v >> up, rem = v - (x << up);
        return !up || x == 255 ? lut[p][x] : lut[p][x] + round((lut[p][x + 1] - lut[p][x]) * rem, up);
    };
    // the noise: blocks of 32 x 32, mixed where they meet
    const int stripes = (h / 2 + 15) / 16 + 1;
    std::vector<i16> noise[3], strip[3];
    int stride[3] = {}, rows[3] = {};
    for (int p = 0; p < planes; ++p) { stride[p] = ((w + 1) >> (p ? sx : 0)) + 48; rows[p] = 34 >> (p ? sy : 0); strip[p].assign(static_cast<size_t>(stripes * rows[p] * stride[p]), 0); }
    for (int y = 0, n = 0; y < (h + 1) / 2; y += 16, ++n) {
        reg = static_cast<u32>(g.seed);
        reg ^= static_cast<u32>((n * 37 + 178) & 255) << 8;
        reg ^= static_cast<u32>((n * 173 + 105) & 255);
        for (int x = 0; x < (w + 1) / 2; x += 16) {
            const int r = random(8), ox = r >> 4, oy = r & 15;
            for (int p = 0; p < planes; ++p) {
                const int px = p ? sx : 0, py = p ? sy : 0, gx = px ? 6 + ox : 9 + ox * 2, gy = py ? 6 + oy : 9 + oy * 2;
                for (int i = 0; i < 34 >> py; ++i) {
                    i16* const o = &strip[p][static_cast<size_t>((n * rows[p] + i) * stride[p] + (px ? x : x * 2))];
                    for (int j = 0; j < 34 >> px; ++j) {
                        int v = grain[p][gy + i][gx + j];
                        if (g.overlap && x) {
                            if (!px && j < 2) v = Clip3(lo, hi, round(j ? o[j] * 17 + v * 27 : o[j] * 27 + v * 17, 5));
                            else if (px && !j) v = Clip3(lo, hi, round(o[j] * 23 + v * 22, 5));
                        }
                        o[j] = static_cast<i16>(v);
                    }
                }
            }
        }
    }
    const auto noise_at = [&](int p, int y, int x) {
        const int py = p ? sy : 0, n = y >> (5 - py), i = y - (n << (5 - py));
        const auto at = [&](int nn, int ii) { return static_cast<int>(strip[p][static_cast<size_t>((nn * rows[p] + ii) * stride[p] + x)]); };
        int v = at(n, i);
        if (n && g.overlap) {
            if (!py && i < 2) v = Clip3(lo, hi, round(i ? at(n - 1, i + 32) * 17 + v * 27 : at(n - 1, i + 32) * 27 + v * 17, 5));
            else if (py && !i) v = Clip3(lo, hi, round(at(n - 1, i + 16) * 23 + v * 22, 5));
        }
        return v;
    };
    size_t total = 0, off[3] = {};
    for (int p = 0; p < planes; ++p) { pic.stride[p] = static_cast<u32>((static_cast<size_t>(f.PlaneW(p)) * sizeof(P) + 63) & ~size_t{63}); off[p] = total; total += size_t{pic.stride[p]} * static_cast<size_t>(f.PlaneH(p)); }
    out.resize(total);
    const int minv = g.restrict_range ? 16 << up : 0, maxl = g.restrict_range ? 235 << up : (256 << up) - 1, maxc = g.restrict_range ? (f.matrix == 0 ? 235 : 240) << up : maxl, top = (1 << bits) - 1;
    const auto src = [&](int p, int y) { return reinterpret_cast<const P*>(f.plane[p].at) + y * f.plane[p].stride; };
    for (int p = 0; p < planes; ++p) {
        const int pw = f.PlaneW(p), ph = f.PlaneH(p);
        const bool on = !p ? g.ny > 0 : g.from_luma || (p == 1 ? g.ncb : g.ncr) > 0;
        for (int y = 0; y < ph; ++y) {
            const P* const s = src(p, y);
            P* const o = reinterpret_cast<P*>(out.data() + off[p] + size_t{pic.stride[p]} * static_cast<size_t>(y));
            if (!on) { std::memcpy(o, s, static_cast<size_t>(pw) * sizeof(P)); continue; }
            const P* const l = p ? src(0, std::min(y << sy, h - 1)) : nullptr;
            for (int x = 0; x < pw; ++x) {
                int m = s[x];
                if (p) {
                    const int lx = x << sx, avg = sx ? (l[lx] + l[std::min(lx + 1, w - 1)] + 1) >> 1 : l[lx];
                    if (g.from_luma) m = avg;
                    else { const int cm = p == 1 ? g.cb_mult : g.cr_mult, cl = p == 1 ? g.cb_luma : g.cr_luma, co = p == 1 ? g.cb_off : g.cr_off; m = Clip3(0, top, ((avg * (cl - 128) + s[x] * (cm - 128)) >> 6) + (co - 256) * (1 << up)); }
                }
                o[x] = static_cast<P>(Clip3(minv, p ? maxc : maxl, s[x] + round(scale(p, m) * noise_at(p, y, x), g.scaling)));
            }
        }
        pic.plane[p] = out.data() + off[p];
    }
}
