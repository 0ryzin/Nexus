// SPDX-License-Identifier: GPL-3.0-or-later
// One tile of an AV1 picture: reading it, and (from the tape that this leaves, by other threads) putting its samples together. Included by av1.cpp. Original NEXUS code.

template <class P> class Tile {
public:
    Tile(Job& j, int row, int col, int number)
        : j_(j), number_(number), s_(j.s), h_(j.h), d_(DspFor(j.s.bit_depth)), arena_(j.arena[static_cast<size_t>(number)]), max_((1 << j.s.bit_depth) - 1), planes_(j.s.mono ? 1 : 3),
          row0_(h_.row_starts[row]), row1_(h_.row_starts[row + 1]), col0_(h_.col_starts[col]), col1_(h_.col_starts[col + 1]) {}

    using Later = std::function<void(int row, std::unique_ptr<Tape>)>;
    // Reads the tile. `later` gets each row of superblocks to be put together; without it that is done here, at once.
    void Run(const u8* data, size_t size, bool keep_cdfs, const Later& later) {
        std::memcpy(&cdf_, j_.cdfs.get(), sizeof cdf_);
        sym_.Start(data, size, !h_.no_cdf_update);
        q_index_ = h_.base_q;
        for (int p = 0; p < planes_; ++p) {
            above_level_[p].assign(static_cast<size_t>(h_.mi_cols + 32), 0);
            above_dc_[p].assign(static_cast<size_t>(h_.mi_cols + 32), 0);
            ref_lr_[p] = Lr{0, {{3, -7, 15}, {3, -7, 15}}, 0, {-32, 31}};
        }
        above_seg_.assign(static_cast<size_t>(h_.mi_cols + 32), 0);
        std::memset(delta_lf_, 0, sizeof delta_lf_);
        SetQuantizers();
        const int size4 = s_.sb128 ? 32 : 16, sb = s_.sb128 ? BLOCK_128X128 : BLOCK_64X64;
        std::unique_ptr<Tape> tape = j_.NewTape();
        tape_ = tape.get();
        for (int r = row0_; r < row1_; r += size4) {
            std::memset(left_level_, 0, sizeof left_level_);
            std::memset(left_dc_, 0, sizeof left_dc_);
            std::memset(left_seg_, 0, sizeof left_seg_);
            for (int c = col0_; c < col1_; c += size4) {
                read_deltas_ = h_.delta_q;
                for (int y = r; y < std::min(r + size4, h_.mi_rows); y += 16) for (int x = c; x < std::min(c + size4, h_.mi_cols); x += 16) CdefIdx(y, x) = -1;
                ReadLr(r, c, size4);
                reading_ = true;
                Partition(r, c, sb);
                if (!later) { PutTogether(r, c, 0, tape->steps.size()); tape->Clear(); }
                else tape->ends.push_back(static_cast<u32>(tape->steps.size()));
            }
            if (j_.bad) return;
            if (!later) { j_.TileAt(number_, std::min(r + size4, row1_)); continue; }
            later((r - row0_) / size4, std::move(tape));
            tape = j_.NewTape();
            tape_ = tape.get();
        }
        j_.Done(std::move(tape));
        if (keep_cdfs) { j_.saved = std::make_shared<Cdfs>(cdf_); j_.saved->ClearCounts(); }
    }

    // Puts a row of superblocks together. Its samples are predicted from the row above, as far as one superblock further to the right.
    void Row(int row, Tape& tape) {
        tape_ = &tape;
        const int size4 = s_.sb128 ? 32 : 16, r = row0_ + row * size4, all = static_cast<int>(tape.ends.size());
        Progress* const above = row ? &j_.Built(number_, row - 1) : nullptr;
        Progress& mine = j_.Built(number_, row);
        for (int k = 0; k < all; ++k) {
            if (above) above->Wait(h_.intrabc ? all : std::min(k + 2, all));
            if (j_.bad) return;
            PutTogether(r, col0_ + k * size4, k ? tape.ends[static_cast<size_t>(k - 1)] : 0, tape.ends[static_cast<size_t>(k)]);
            mine.Set(k + 1);
        }
        j_.TileAt(number_, std::min(r + size4, row1_));
    }

private:
    void PutTogether(int r, int c, size_t from, size_t to) {
        reading_ = false;
        ClearDecoded(r, c, s_.sb128 ? 32 : 16);
        for (size_t i = from; i < to; ++i) {
            const Step& q = tape_->steps[i];
            b_ = q.b; above_ = q.above; left_ = q.left;
            r_ = q.r; c_ = q.c; size_ = q.size; w4_ = W4(size_); h4_ = H4(size_);
            chroma_ = q.chroma; lossless_ = q.lossless; interintra_ = q.interintra; use_filter_intra_ = q.use_filter_intra; local_ok_ = q.local_ok;
            for (int k = 0; k < 2; ++k) { avail_u_[k] = q.avail_u[k]; avail_l_[k] = q.avail_l[k]; angle_[k] = q.angle[k]; cfl_[k] = q.cfl[k]; map_at_[k] = tape_->maps.data() + q.maps[k]; }
            interintra_mode_ = q.interintra_mode; wedge_index_ = q.wedge_index; wedge_sign_ = q.wedge_sign; mask_type_ = q.mask_type; compound_type_ = q.compound_type; filter_mode_ = q.filter_mode;
            std::memcpy(local_, q.local, sizeof local_);
            std::memcpy(colors_v_, q.colors_v, sizeof colors_v_);
            if (b_->is_inter) Predict();
            Residual();
        }
    }
    void Note() {
        Step& q = tape_->steps.emplace_back();
        q.b = b_; q.above = above_; q.left = left_;
        q.r = r_; q.c = c_; q.size = static_cast<u8>(size_);
        q.chroma = chroma_; q.lossless = lossless_; q.interintra = interintra_; q.use_filter_intra = use_filter_intra_; q.local_ok = local_ok_;
        for (int k = 0; k < 2; ++k) { q.avail_u[k] = avail_u_[k]; q.avail_l[k] = avail_l_[k]; q.angle[k] = static_cast<i8>(angle_[k]); q.cfl[k] = static_cast<i16>(cfl_[k]); q.maps[k] = map_from_[k]; }
        q.interintra_mode = static_cast<u8>(interintra_mode_); q.wedge_index = static_cast<u8>(wedge_index_); q.wedge_sign = static_cast<u8>(wedge_sign_); q.mask_type = static_cast<u8>(mask_type_);
        q.compound_type = static_cast<u8>(compound_type_); q.filter_mode = static_cast<u8>(filter_mode_);
        std::memcpy(q.local, local_, sizeof q.local);
        std::memcpy(q.colors_v, colors_v_, sizeof q.colors_v);
    }
    // ---- where things are ----
    Block*& At(int r, int c) { return j_.blocks[static_cast<size_t>(r) * static_cast<size_t>(j_.stride4) + static_cast<size_t>(c)]; }
    i8& CdefIdx(int r, int c) { return j_.cdef_idx[static_cast<size_t>(r >> 4) * static_cast<size_t>((h_.mi_cols + 15) >> 4) + static_cast<size_t>(c >> 4)]; }
    size_t Place(int r, int c) const { return static_cast<size_t>(r) * static_cast<size_t>(j_.stride4) + static_cast<size_t>(c); }
    bool Inside(int r, int c) const { return c >= col0_ && c < col1_ && r >= row0_ && r < row1_; }
    P* Cur(int p, int x, int y) { return reinterpret_cast<P*>(j_.cur[p].at) + y * j_.cur[p].stride + x; }
    ptrdiff_t Stride(int p) const { return j_.cur[p].stride; }
    int Sx(int p) const { return p ? s_.sx : 0; }
    int Sy(int p) const { return p ? s_.sy : 0; }
    static int W4(int size) { return Num_4x4_Blocks_Wide[size]; }
    static int H4(int size) { return Num_4x4_Blocks_High[size]; }
    bool SegOn(int f) const { return h_.seg_enabled && h_.seg.on[b_->segment][f]; }

    void ClearDecoded(int r, int c, int size4) {
        for (int p = 0; p < planes_; ++p) {
            const int sx = Sx(p), sy = Sy(p), w = (col1_ - c) >> sx, h = (row1_ - r) >> sy;
            for (int y = -1; y <= size4 >> sy; ++y)
                for (int x = -1; x <= size4 >> sx; ++x) decoded_[p][y + 1][x + 1] = (y < 0 && x < w) || (x < 0 && y < h);
            decoded_[p][(size4 >> sy) + 1][0] = 0;
        }
    }

    // ---- restoration units (5.11.57) ----
    int SubexpBool(int n, int k) {
        for (int i = 0, mk = 0;; ++i) {
            const int b2 = i ? k + i - 1 : k, a = 1 << b2;
            if (n <= mk + 3 * a) return sym_.Ns(n - mk) + mk;
            if (!sym_.L(1)) return sym_.L(b2) + mk;
            mk += a;
        }
    }
    static int Recenter(int r, int v) { return v > 2 * r ? v : v & 1 ? r - ((v + 1) >> 1) : r + (v >> 1); }
    int SignedSubexp(int low, int high, int k, int r) {
        const int mx = high - low;
        r -= low;
        const int v = SubexpBool(mx, k);
        return ((r << 1) <= mx ? Recenter(r, v) : mx - 1 - Recenter(mx - 1 - r, v)) + low;
    }
    void ReadLr(int r, int c, int size4) {
        if (h_.intrabc) return;
        for (int p = 0; p < planes_; ++p) {
            if (!h_.lr_type[p]) continue;
            const int sx = Sx(p), sy = Sy(p), size = h_.lr_size[p];
            const int r0 = (r * (4 >> sy) + size - 1) / size, r1 = std::min(j_.unit_rows[p], ((r + size4) * (4 >> sy) + size - 1) / size);
            const int num = (4 >> sx) * (h_.superres ? h_.denom : 1), den = size * (h_.superres ? 8 : 1);
            const int c0 = (c * num + den - 1) / den, c1 = std::min(j_.unit_cols[p], ((c + size4) * num + den - 1) / den);
            for (int y = r0; y < r1; ++y) for (int x = c0; x < c1; ++x) ReadUnit(p, j_.units[p][static_cast<size_t>(y * j_.unit_cols[p] + x)]);
        }
    }
    void ReadUnit(int p, Lr& u) {
        const int kind = h_.lr_type[p];
        u.type = kind == 1 ? sym_.S(cdf_.wiener) : kind == 2 ? 2 * sym_.S(cdf_.sgrproj) : sym_.S(cdf_.restoration);
        Lr& ref = ref_lr_[p];
        if (u.type == 1) {
            for (int pass = 0; pass < 2; ++pass) {
                u.wiener[pass][0] = 0;
                for (int k = p ? 1 : 0; k < 3; ++k) ref.wiener[pass][k] = u.wiener[pass][k] = static_cast<i8>(SignedSubexp(Wiener_Taps_Min[k], Wiener_Taps_Max[k] + 1, Wiener_Taps_K[k], ref.wiener[pass][k]));
            }
        } else if (u.type == 2) {
            u.set = static_cast<u8>(sym_.L(4));
            for (int i = 0; i < 2; ++i) {
                int v = 0;
                if (Sgr_Params[u.set][i * 2]) v = SignedSubexp(Sgrproj_Xqd_Min[i], Sgrproj_Xqd_Max[i] + 1, 4, ref.xqd[i]);
                else if (i == 1) v = Clip3(Sgrproj_Xqd_Min[1], Sgrproj_Xqd_Max[1], 128 - ref.xqd[0]);
                ref.xqd[i] = u.xqd[i] = static_cast<i8>(v);
            }
        }
    }

    // ---- partitions (5.11.4) ----
    void Partition(int r, int c, int size) {
        if (r >= h_.mi_rows || c >= h_.mi_cols) return;
        const int n4 = W4(size), half = n4 >> 1, quarter = half >> 1;
        const bool rows = r + half < h_.mi_rows, cols = c + half < h_.mi_cols;
        int kind = PARTITION_NONE;
        if (size >= BLOCK_8X8) {
            const int bsl = Mi_Width_Log2[size];
            const bool above = Inside(r - 1, c) && Mi_Width_Log2[At(r - 1, c)->size] < bsl, left = Inside(r, c - 1) && Mi_Height_Log2[At(r, c - 1)->size] < bsl;
            const int ctx = left * 2 + above;
            u16* cdf = bsl == 1 ? cdf_.part8[ctx] : bsl == 2 ? cdf_.part16[ctx] : bsl == 3 ? cdf_.part32[ctx] : bsl == 4 ? cdf_.part64[ctx] : cdf_.part128[ctx];
            const int n = bsl == 1 ? 4 : bsl == 5 ? 8 : 10;
            if (rows && cols) kind = sym_.Get(cdf, n);
            else if (rows || cols) {
                const auto one = [&](int k) { return cdf[k] - (k ? cdf[k - 1] : 0); };
                int sum = 0;
                if (cols) sum = one(PARTITION_VERT) + one(PARTITION_SPLIT) + (n > 4 ? one(PARTITION_HORZ_A) + one(PARTITION_VERT_A) + one(PARTITION_VERT_B) + (n > 8 ? one(PARTITION_VERT_4) : 0) : 0);
                else sum = one(PARTITION_HORZ) + one(PARTITION_SPLIT) + (n > 4 ? one(PARTITION_HORZ_A) + one(PARTITION_HORZ_B) + one(PARTITION_VERT_A) + (n > 8 ? one(PARTITION_HORZ_4) : 0) : 0);
                u16 two[3] = {static_cast<u16>(32768 - sum), 32768, 0};
                const bool was = sym_.adapt;
                sym_.adapt = false;
                const int split = sym_.Get(two, 2);
                sym_.adapt = was;
                kind = split ? PARTITION_SPLIT : cols ? PARTITION_HORZ : PARTITION_VERT;
            } else kind = PARTITION_SPLIT;
        }
        const int sub = Partition_Subsize[kind][size], split = Partition_Subsize[PARTITION_SPLIT][size];
        if (sub >= 22 || (planes_ > 1 && SubSize(sub, s_.sx, s_.sy) >= 22)) Bad("a partition that cannot be");
        switch (kind) {
        case PARTITION_NONE: DecodeBlock(r, c, sub); break;
        case PARTITION_HORZ: DecodeBlock(r, c, sub); if (rows) DecodeBlock(r + half, c, sub); break;
        case PARTITION_VERT: DecodeBlock(r, c, sub); if (cols) DecodeBlock(r, c + half, sub); break;
        case PARTITION_SPLIT: Partition(r, c, sub); Partition(r, c + half, sub); Partition(r + half, c, sub); Partition(r + half, c + half, sub); break;
        case PARTITION_HORZ_A: DecodeBlock(r, c, split); DecodeBlock(r, c + half, split); DecodeBlock(r + half, c, sub); break;
        case PARTITION_HORZ_B: DecodeBlock(r, c, sub); DecodeBlock(r + half, c, split); DecodeBlock(r + half, c + half, split); break;
        case PARTITION_VERT_A: DecodeBlock(r, c, split); DecodeBlock(r + half, c, split); DecodeBlock(r, c + half, sub); break;
        case PARTITION_VERT_B: DecodeBlock(r, c, sub); DecodeBlock(r, c + half, split); DecodeBlock(r + half, c + half, split); break;
        case PARTITION_HORZ_4: for (int k = 0; k < 4; ++k) if (r + quarter * k < h_.mi_rows) DecodeBlock(r + quarter * k, c, sub); break;
        default: for (int k = 0; k < 4; ++k) if (c + quarter * k < h_.mi_cols) DecodeBlock(r, c + quarter * k, sub); break;
        }
    }

    // ---- a block (5.11.5) ----
    void DecodeBlock(int r, int c, int size) {
        Block& b = arena_.emplace_back();
        b_ = &b;
        r_ = r; c_ = c; size_ = size;
        w4_ = W4(size); h4_ = H4(size);
        b.size = static_cast<u8>(size);
        chroma_ = planes_ > 1 && !(h4_ == 1 && s_.sy && !(r & 1)) && !(w4_ == 1 && s_.sx && !(c & 1));
        above_ = Inside(r - 1, c) ? At(r - 1, c) : nullptr;
        left_ = Inside(r, c - 1) ? At(r, c - 1) : nullptr;
        avail_u_[0] = above_; avail_l_[0] = left_;
        avail_u_[1] = chroma_ && (s_.sy && h4_ == 1 ? Inside(r - 2, c) : above_ != nullptr);
        avail_l_[1] = chroma_ && (s_.sx && w4_ == 1 ? Inside(r, c - 2) : left_ != nullptr);
        interintra_ = false; wedge_interintra_ = false; use_filter_intra_ = false; angle_[0] = angle_[1] = 0; compound_type_ = COMPOUND_AVERAGE;
        if (h_.intra) IntraFrameInfo(); else InterFrameInfo();
        PaletteTokens();
        ReadBlockTxSize();
        if (b.skip) ResetContexts();
        const int rows = std::min(h4_, h_.mi_rows - r), cols = std::min(w4_, h_.mi_cols - c);
        for (int y = 0; y < rows; ++y) {
            Block** to = &At(r + y, c);
            for (int x = 0; x < cols; ++x) to[x] = &b;
            std::memset(&j_.segments[Place(r + y, c)], b.segment, static_cast<size_t>(cols));
        }
        if (b.is_inter && b.motion_mode == LOCALWARP) EstimateWarp();
        Note();
        Residual();
    }
    void ResetContexts() {
        for (int p = 0; p < (chroma_ ? 3 : 1); ++p) {
            const int sx = Sx(p), sy = Sy(p), x0 = c_ >> sx, y0 = (r_ & 31) >> sy, n = std::max(1, w4_ >> sx), m = std::max(1, h4_ >> sy);
            std::memset(&above_level_[p][static_cast<size_t>(x0)], 0, static_cast<size_t>(n));
            std::memset(&above_dc_[p][static_cast<size_t>(x0)], 0, static_cast<size_t>(n));
            std::memset(left_level_[p] + y0, 0, static_cast<size_t>(m));
            std::memset(left_dc_[p] + y0, 0, static_cast<size_t>(m));
        }
    }

    // ---- what a block says about itself ----
    void IntraFrameInfo() {
        Block& b = *b_;
        if (h_.seg_pre_skip) IntraSegment();
        ReadSkip();
        if (!h_.seg_pre_skip) IntraSegment();
        lossless_ = h_.lossless[b.segment];
        ReadCdef();
        ReadDeltas();
        b.intrabc = h_.intrabc && sym_.S(cdf_.intrabc);
        if (b.intrabc) {
            b.is_inter = 1;
            b.ref[0] = INTRA_FRAME;
            b.interp[0] = b.interp[1] = 3;
            FindMvStack(false);
            AssignMv(false);
            return;
        }
        const int a = Intra_Mode_Context[above_ ? above_->y_mode : 0], l = Intra_Mode_Context[left_ ? left_->y_mode : 0];
        b.y_mode = static_cast<u8>(sym_.S(cdf_.intra_y[a][l]));
        IntraRest();
    }
    void IntraRest() {
        Block& b = *b_;
        const auto directional = [](int m) { return m >= V_PRED && m <= D67_PRED; };
        if (size_ >= BLOCK_8X8 && directional(b.y_mode)) angle_[0] = sym_.S(cdf_.angle[b.y_mode - V_PRED]) - 3;
        if (chroma_) {
            const bool cfl = lossless_ ? SubSize(size_, s_.sx, s_.sy) == BLOCK_4X4 : std::max(w4_, h4_) <= 8;
            b.uv_mode = static_cast<u8>(cfl ? sym_.S(cdf_.uv_cfl[b.y_mode]) : sym_.S(cdf_.uv_no_cfl[b.y_mode]));
            if (b.uv_mode == UV_CFL_PRED) {
                const int signs = sym_.S(cdf_.cfl_sign), u = (signs + 1) / 3, v = (signs + 1) % 3; // 0 none, 1 negative, 2 positive
                cfl_[0] = u ? 1 + sym_.S(cdf_.cfl_alpha[(u - 1) * 3 + v]) : 0;
                if (u == 1) cfl_[0] = -cfl_[0];
                cfl_[1] = v ? 1 + sym_.S(cdf_.cfl_alpha[(v - 1) * 3 + u]) : 0;
                if (v == 1) cfl_[1] = -cfl_[1];
            }
            if (size_ >= BLOCK_8X8 && directional(b.uv_mode)) angle_[1] = sym_.S(cdf_.angle[b.uv_mode - V_PRED]) - 3;
        }
        if (size_ >= BLOCK_8X8 && w4_ <= 16 && h4_ <= 16 && h_.screen) PaletteInfo();
        if (s_.filter_intra && b.y_mode == DC_PRED && !b.pal[0] && std::max(w4_, h4_) <= 8 && sym_.S(cdf_.filter_intra[size_])) {
            use_filter_intra_ = true;
            filter_mode_ = sym_.S(cdf_.filter_mode);
        }
    }
    void IntraSegment() { if (h_.seg_enabled) ReadSegment(); else b_->segment = 0; }
    void ReadSegment() {
        const int ul = above_ && left_ ? j_.segments[Place(r_ - 1, c_ - 1)] : -1, u = above_ ? j_.segments[Place(r_ - 1, c_)] : -1, l = left_ ? j_.segments[Place(r_, c_ - 1)] : -1;
        const int pred = u == -1 ? (l == -1 ? 0 : l) : l == -1 ? u : ul == u ? u : l;
        if (b_->skip) { b_->segment = static_cast<u8>(pred); return; }
        const int ctx = ul < 0 ? 0 : ul == u && ul == l ? 2 : ul == u || ul == l || u == l ? 1 : 0;
        const int d = sym_.S(cdf_.seg_id[ctx]), max = h_.seg_last + 1;
        int v;
        const auto near = [&] { return d & 1 ? pred + ((d + 1) >> 1) : pred - (d >> 1); };
        if (!pred) v = d;
        else if (pred >= max - 1) v = max - d - 1;
        else if (2 * pred < max) v = d <= 2 * pred ? near() : d;
        else v = d <= 2 * (max - pred - 1) ? near() : max - (d + 1);
        b_->segment = static_cast<u8>(Clip3(0, h_.seg_last, v));
    }
    void InterSegment(bool pre) {
        Block& b = *b_;
        if (!h_.seg_enabled) { b.segment = 0; return; }
        int pred = 7;
        for (int y = 0; y < std::min(h_.mi_rows - r_, h4_); ++y) for (int x = 0; x < std::min(h_.mi_cols - c_, w4_); ++x) pred = std::min<int>(pred, j_.prev_segments ? j_.prev_segments[Place(r_ + y, c_ + x)] : 0);
        if (!h_.seg_update_map) { b.segment = static_cast<u8>(pred); return; }
        if (pre && !h_.seg_pre_skip) { b.segment = 0; return; }
        const auto note = [&](int v) { std::memset(&above_seg_[static_cast<size_t>(c_)], v, static_cast<size_t>(w4_)); std::memset(left_seg_ + (r_ & 31), v, static_cast<size_t>(h4_)); };
        if (!pre && b.skip) { note(0); ReadSegment(); return; }
        if (h_.seg_temporal) {
            const int ok = sym_.S(cdf_.seg_pred[left_seg_[r_ & 31] + above_seg_[static_cast<size_t>(c_)]]);
            if (ok) b.segment = static_cast<u8>(pred); else ReadSegment();
            note(ok);
        } else ReadSegment();
    }
    void ReadSkip() { b_->skip = h_.seg_pre_skip && SegOn(SEG_SKIP) ? 1 : static_cast<u8>(sym_.S(cdf_.skip[(above_ ? above_->skip : 0) + (left_ ? left_->skip : 0)])); }
    void ReadCdef() {
        if (b_->skip || h_.coded_lossless || !s_.cdef || h_.intrabc) return;
        if (CdefIdx(r_, c_) != -1) return;
        const i8 v = static_cast<i8>(sym_.L(h_.cdef_bits));
        for (int y = r_ & ~15; y < std::min(r_ + h4_, h_.mi_rows); y += 16) for (int x = c_ & ~15; x < std::min(c_ + w4_, h_.mi_cols); x += 16) CdefIdx(y, x) = v;
    }
    int DeltaAbs(u16 (&cdf)[5]) {
        int v = sym_.S(cdf);
        if (v == 3) { const int n = sym_.L(3) + 1; v = sym_.L(n) + (1 << n) + 1; }
        return v && sym_.L(1) ? -v : v;
    }
    void ReadDeltas() {
        const bool first = read_deltas_;
        read_deltas_ = false;
        if (first && !(size_ == (s_.sb128 ? BLOCK_128X128 : BLOCK_64X64) && b_->skip)) {
            if (const int d = DeltaAbs(cdf_.delta_q)) q_index_ = Clip3(1, 255, q_index_ + d * (1 << h_.delta_q_res));
            if (h_.delta_lf)
                for (int i = 0; i < (h_.delta_lf_multi ? (planes_ > 1 ? 4 : 2) : 1); ++i)
                    delta_lf_[i] = static_cast<i8>(Clip3(-63, 63, delta_lf_[i] + DeltaAbs(h_.delta_lf_multi ? cdf_.delta_lf_multi[i] : cdf_.delta_lf) * (1 << h_.delta_lf_res)));
            SetQuantizers();
        }
        std::memcpy(b_->delta_lf, delta_lf_, 4);
    }
    int QIndex(int segment, bool plain) const {
        const int base = !plain && h_.delta_q ? q_index_ : h_.base_q;
        return h_.seg_enabled && h_.seg.on[segment][SEG_ALT_Q] ? Clip3(0, 255, base + h_.seg.data[segment][SEG_ALT_Q]) : base;
    }
    void SetQuantizers() {
        const int k = (s_.bit_depth - 8) >> 1;
        for (int g = 0; g < (h_.seg_enabled ? 8 : 1); ++g) {
            const int q = QIndex(g, false);
            const int dc[3] = {h_.dc_y, h_.dc_u, h_.dc_v}, ac[3] = {0, h_.ac_u, h_.ac_v};
            for (int p = 0; p < 3; ++p) { quant_[g][p][0] = Dc_Qlookup[k][Clip3(0, 255, q + dc[p])]; quant_[g][p][1] = Ac_Qlookup[k][Clip3(0, 255, q + ac[p])]; }
        }
    }

    // ---- palettes (5.11.46) ----
    int PaletteCache(int plane, u16* cache) {
        const int an = above_ && (r_ * 4) % 64 ? above_->pal[plane] : 0, ln = left_ ? left_->pal[plane] : 0;
        const u16* const a = above_ ? above_->colors[plane] : nullptr;
        const u16* const l = left_ ? left_->colors[plane] : nullptr;
        int n = 0, i = 0, k = 0;
        const auto add = [&](u16 v) { if (!n || cache[n - 1] != v) cache[n++] = v; };
        while (i < an && k < ln) {
            if (l[k] < a[i]) add(l[k++]);
            else { if (l[k] == a[i]) ++k; add(a[i++]); }
        }
        while (i < an) add(a[i++]);
        while (k < ln) add(l[k++]);
        return n;
    }
    void Colors(int plane, int n, u16* out) {
        const int bits = s_.bit_depth;
        u16 cache[16];
        const int cn = PaletteCache(plane, cache);
        int idx = 0;
        for (int i = 0; i < cn && idx < n; ++i) if (sym_.L(1)) out[idx++] = cache[i];
        if (idx < n) {
            out[idx++] = static_cast<u16>(sym_.L(bits));
            if (idx < n) {
                int b = bits - 3 + sym_.L(2);
                while (idx < n) {
                    const int d = sym_.L(b) + (plane ? 0 : 1);
                    out[idx] = static_cast<u16>(std::min(max_, out[idx - 1] + d));
                    b = std::min(b, CeilLog2((1 << bits) - out[idx] - (plane ? 0 : 1)));
                    ++idx;
                }
            }
        }
        std::sort(out, out + n);
    }
    void PaletteInfo() {
        Block& b = *b_;
        const int ctx = Mi_Width_Log2[size_] + Mi_Height_Log2[size_] - 2, bits = s_.bit_depth;
        if (b.y_mode == DC_PRED && sym_.S(cdf_.pal_y[ctx][(above_ && above_->pal[0]) + (left_ && left_->pal[0])])) {
            const int n = sym_.S(cdf_.pal_y_size[ctx]) + 2;
            Colors(0, n, b.colors[0]);
            b.pal[0] = static_cast<u8>(n);
        }
        if (chroma_ && b.uv_mode == DC_PRED && sym_.S(cdf_.pal_uv[b.pal[0] > 0])) {
            const int n = sym_.S(cdf_.pal_uv_size[ctx]) + 2;
            Colors(1, n, b.colors[1]);
            b.pal[1] = static_cast<u8>(n);
            if (sym_.L(1)) {
                const int m = bits - 4 + sym_.L(2), wrap = 1 << bits;
                int v = sym_.L(bits);
                colors_v_[0] = static_cast<u16>(v);
                for (int i = 1; i < n; ++i) {
                    int d = sym_.L(m);
                    if (d && sym_.L(1)) d = -d;
                    v += d;
                    if (v < 0) v += wrap;
                    if (v >= wrap) v -= wrap;
                    colors_v_[i] = static_cast<u16>(Clip3(0, max_, v));
                }
            } else for (int i = 0; i < n; ++i) colors_v_[i] = static_cast<u16>(sym_.L(bits));
        }
    }
    void ColorMap(u8* map, int n, bool uv, int bw, int bh, int sw, int sh) { // a stride of 64; bw x bh, of which sw x sh are in the picture
        map[0] = static_cast<u8>(sym_.Ns(n));
        for (int i = 1; i < sh + sw - 1; ++i)
            for (int x = std::min(i, sw - 1); x >= std::max(0, i - sh + 1); --x) {
                const int y = i - x;
                const u8* const m = map + y * 64 + x;
                int score[8] = {}, order[8] = {0, 1, 2, 3, 4, 5, 6, 7};
                if (x) score[m[-1]] += 2;
                if (x && y) score[m[-65]] += 1;
                if (y) score[m[-64]] += 2;
                for (int k = 0; k < 3; ++k) {
                    int best = k;
                    for (int q = k + 1; q < n; ++q) if (score[q] > score[best]) best = q;
                    if (best != k) { std::rotate(score + k, score + best, score + best + 1); std::rotate(order + k, order + best, order + best + 1); }
                }
                const int ctx = Palette_Color_Context[score[0] * Palette_Color_Hash_Multipliers[0] + score[1] * Palette_Color_Hash_Multipliers[1] + score[2] * Palette_Color_Hash_Multipliers[2]];
                if (ctx < 0) Bad("a palette");
                u16* cdf = nullptr;
                switch (n) {
                case 2: cdf = uv ? cdf_.pal2uv[ctx] : cdf_.pal2y[ctx]; break;
                case 3: cdf = uv ? cdf_.pal3uv[ctx] : cdf_.pal3y[ctx]; break;
                case 4: cdf = uv ? cdf_.pal4uv[ctx] : cdf_.pal4y[ctx]; break;
                case 5: cdf = uv ? cdf_.pal5uv[ctx] : cdf_.pal5y[ctx]; break;
                case 6: cdf = uv ? cdf_.pal6uv[ctx] : cdf_.pal6y[ctx]; break;
                case 7: cdf = uv ? cdf_.pal7uv[ctx] : cdf_.pal7y[ctx]; break;
                default: cdf = uv ? cdf_.pal8uv[ctx] : cdf_.pal8y[ctx]; break;
                }
                map[y * 64 + x] = static_cast<u8>(order[sym_.Get(cdf, n)]);
            }
        for (int y = 0; y < sh; ++y) std::memset(map + y * 64 + sw, map[y * 64 + sw - 1], static_cast<size_t>(bw - sw));
        for (int y = sh; y < bh; ++y) std::memcpy(map + y * 64, map + (sh - 1) * 64, static_cast<size_t>(bw));
    }
    void PaletteTokens() {
        if (!b_->pal[0] && !b_->pal[1]) return;
        int bw = w4_ * 4, bh = h4_ * 4, sw = std::min(bw, (h_.mi_cols - c_) * 4), sh = std::min(bh, (h_.mi_rows - r_) * 4);
        const auto keep = [&](int k, int rows) { std::vector<u8>& m = tape_->maps; map_from_[k] = static_cast<u32>(m.size()); m.insert(m.end(), map_[k], map_[k] + rows * 64); };
        if (b_->pal[0]) { ColorMap(map_[0], b_->pal[0], false, bw, bh, sw, sh); keep(0, bh); }
        if (!b_->pal[1]) return;
        bh >>= s_.sy; bw >>= s_.sx; sh >>= s_.sy; sw >>= s_.sx;
        if (bw < 4) { bw += 2; sw += 2; }
        if (bh < 4) { bh += 2; sh += 2; }
        ColorMap(map_[1], b_->pal[1], true, bw, bh, sw, sh);
        keep(1, bh);
    }

    // ---- transform sizes (5.11.15 to 17) ----
    int AboveTxWidth(int r, int c) {
        if (r == r_) {
            if (!above_) return 64;
            const Block& a = *At(r - 1, c);
            if (a.skip && a.is_inter) return 4 * W4(a.size);
        }
        return Tx_Width[j_.inter_tx[Place(r - 1, c)]];
    }
    int LeftTxHeight(int r, int c) {
        if (c == c_) {
            if (!left_) return 64;
            const Block& a = *At(r, c - 1);
            if (a.skip && a.is_inter) return 4 * H4(a.size);
        }
        return Tx_Height[j_.inter_tx[Place(r, c - 1)]];
    }
    void SetInterTx(int r, int c, int w, int h, int tx) {
        Same(&j_.inter_tx[Place(r, c)], j_.stride4, tx, w, std::min(h, h_.mi_rows - r)); // (to the right there is room)
    }
    void ReadBlockTxSize() {
        Block& b = *b_;
        const int max = Max_Tx_Size_Rect[size_];
        if (h_.tx_mode == 2 && size_ > BLOCK_4X4 && b.is_inter && !b.skip && !lossless_) {
            const int w = Tx_Width[max] / 4, h = Tx_Height[max] / 4;
            for (int r = r_; r < r_ + h4_; r += h) for (int c = c_; c < c_ + w4_; c += w) VarTx(r, c, max, 0);
            return;
        }
        int tx = lossless_ ? static_cast<int>(TX_4X4) : max;
        if (!lossless_ && size_ > BLOCK_4X4 && (!b.skip || !b.is_inter) && h_.tx_mode == 2) {
            const int mw = Tx_Width[max], mh = Tx_Height[max];
            const int aw = !above_ ? 0 : above_->is_inter ? 4 * W4(above_->size) : AboveTxWidth(r_, c_), lh = !left_ ? 0 : left_->is_inter ? 4 * H4(left_->size) : LeftTxHeight(r_, c_);
            const int ctx = (aw >= mw) + (lh >= mh), depth = Max_Tx_Depth[size_];
            int d = depth == 4 ? sym_.S(cdf_.tx64[ctx]) : depth == 3 ? sym_.S(cdf_.tx32[ctx]) : depth == 2 ? sym_.S(cdf_.tx16[ctx]) : sym_.S(cdf_.tx8[ctx]);
            while (d--) tx = Split_Tx_Size[tx];
        }
        b.tx_size = static_cast<u8>(tx);
        SetInterTx(r_, c_, w4_, h4_, tx);
    }
    void VarTx(int r, int c, int tx, int depth) {
        if (r >= h_.mi_rows || c >= h_.mi_cols) return;
        bool split = false;
        if (tx != TX_4X4 && depth < 2) {
            const int above = AboveTxWidth(r, c) < Tx_Width[tx], left = LeftTxHeight(r, c) < Tx_Height[tx], size = std::min(64, 4 * std::max(w4_, h4_));
            const int most = FloorLog2(static_cast<u32>(size)) - 2; // TX_4X4.. of that size
            const int ctx = (Tx_Size_Sqr_Up[tx] != most) * 3 + (4 - most) * 6 + above + left;
            split = sym_.S(cdf_.txfm_split[ctx]);
        }
        const int w = Tx_Width[tx] / 4, h = Tx_Height[tx] / 4;
        if (split) {
            const int sub = Split_Tx_Size[tx], sw = Tx_Width[sub] / 4, sh = Tx_Height[sub] / 4;
            for (int y = 0; y < h; y += sh) for (int x = 0; x < w; x += sw) VarTx(r + y, c + x, sub, depth + 1);
        } else { SetInterTx(r, c, w, h, tx); b_->tx_size = static_cast<u8>(tx); }
    }

    // ---- inter blocks ----
    void InterFrameInfo() {
        Block& b = *b_;
        left_ref_[0] = left_ ? left_->ref[0] : 0; left_ref_[1] = left_ ? left_->ref[1] : -1;
        above_ref_[0] = above_ ? above_->ref[0] : 0; above_ref_[1] = above_ ? above_->ref[1] : -1;
        left_intra_ = left_ref_[0] <= 0; above_intra_ = above_ref_[0] <= 0;
        left_single_ = left_ref_[1] <= 0; above_single_ = above_ref_[1] <= 0;
        InterSegment(true);
        if (!(SegOn(SEG_SKIP) || SegOn(SEG_REF_FRAME) || SegOn(SEG_GLOBALMV) || !h_.skip_mode || w4_ < 2 || h4_ < 2))
            b.skip_mode = static_cast<u8>(sym_.S(cdf_.skip_mode[(above_ ? above_->skip_mode : 0) + (left_ ? left_->skip_mode : 0)]));
        if (b.skip_mode) b.skip = 1; else ReadSkip();
        if (!h_.seg_pre_skip) InterSegment(false);
        lossless_ = h_.lossless[b.segment];
        ReadCdef();
        ReadDeltas();
        if (b.skip_mode) b.is_inter = 1;
        else if (SegOn(SEG_REF_FRAME)) b.is_inter = h_.seg.data[b.segment][SEG_REF_FRAME] != INTRA_FRAME;
        else if (SegOn(SEG_GLOBALMV)) b.is_inter = 1;
        else {
            const int ctx = above_ && left_ ? (left_intra_ && above_intra_ ? 3 : left_intra_ || above_intra_) : above_ || left_ ? 2 * (above_ ? above_intra_ : left_intra_) : 0;
            b.is_inter = static_cast<u8>(sym_.S(cdf_.is_inter[ctx]));
        }
        if (b.is_inter) { InterBlockInfo(); return; }
        b.ref[0] = INTRA_FRAME;
        b.ref[1] = NONE;
        b.y_mode = static_cast<u8>(sym_.S(cdf_.y_mode[Size_Group[size_]]));
        IntraRest();
    }
    int CountRefs(int t) const { return (above_ ? (above_ref_[0] == t) + (above_ref_[1] == t) : 0) + (left_ ? (left_ref_[0] == t) + (left_ref_[1] == t) : 0); }
    static int Less(int a, int b) { return a < b ? 0 : a == b ? 1 : 2; }
    int CtxFwd() const { return Less(CountRefs(1) + CountRefs(2) + CountRefs(3) + CountRefs(4), CountRefs(5) + CountRefs(6) + CountRefs(7)); }
    int CtxLast12() const { return Less(CountRefs(1) + CountRefs(2), CountRefs(3) + CountRefs(4)); }
    int CtxLast() const { return Less(CountRefs(1), CountRefs(2)); }
    int CtxGold() const { return Less(CountRefs(3), CountRefs(4)); }
    int CtxBwd() const { return Less(CountRefs(5) + CountRefs(6), CountRefs(7)); }
    int CtxBwd1() const { return Less(CountRefs(5), CountRefs(6)); }
    int CompModeCtx() const {
        const auto back = [](int r) { return r >= BWDREF_FRAME; };
        if (above_ && left_) {
            if (above_single_ && left_single_) return back(above_ref_[0]) ^ back(left_ref_[0]);
            if (above_single_) return 2 + (back(above_ref_[0]) || above_intra_);
            if (left_single_) return 2 + (back(left_ref_[0]) || left_intra_);
            return 4;
        }
        if (above_) return above_single_ ? back(above_ref_[0]) : 3;
        if (left_) return left_single_ ? back(left_ref_[0]) : 3;
        return 1;
    }
    int CompRefTypeCtx() const {
        const auto same = [](int a, int b) { return (a >= BWDREF_FRAME) == (b >= BWDREF_FRAME); };
        const bool ac = above_ && !above_intra_ && !above_single_, lc = left_ && !left_intra_ && !left_single_;
        const bool au = ac && same(above_ref_[0], above_ref_[1]), lu = lc && same(left_ref_[0], left_ref_[1]);
        if (above_ && !above_intra_ && left_ && !left_intra_) {
            const int sd = same(above_ref_[0], left_ref_[0]);
            if (!ac && !lc) return 1 + 2 * sd;
            if (!ac) return lu ? 3 + sd : 1;
            if (!lc) return au ? 3 + sd : 1;
            if (!au && !lu) return 0;
            if (!au || !lu) return 2;
            return 3 + ((above_ref_[0] == BWDREF_FRAME) == (left_ref_[0] == BWDREF_FRAME));
        }
        if (above_ && left_) return ac ? 1 + 2 * au : lc ? 1 + 2 * lu : 2;
        return ac ? 4 * au : lc ? 4 * lu : 2;
    }
    void ReadRefs() {
        Block& b = *b_;
        const auto set = [&](int a, int k) { b.ref[0] = static_cast<i8>(a); b.ref[1] = static_cast<i8>(k); };
        if (b.skip_mode) return set(h_.skip_refs[0], h_.skip_refs[1]);
        if (SegOn(SEG_REF_FRAME)) return set(h_.seg.data[b.segment][SEG_REF_FRAME], NONE);
        if (SegOn(SEG_SKIP) || SegOn(SEG_GLOBALMV)) return set(LAST_FRAME, NONE);
        if (h_.reference_select && std::min(w4_, h4_) >= 2 && sym_.S(cdf_.comp_mode[CompModeCtx()])) {
            if (!sym_.S(cdf_.comp_ref_type[CompRefTypeCtx()])) { // both from the same side
                if (sym_.S(cdf_.uni_comp[CtxFwd()][0])) return set(BWDREF_FRAME, ALTREF_FRAME);
                if (!sym_.S(cdf_.uni_comp[Less(CountRefs(2), CountRefs(3) + CountRefs(4))][1])) return set(LAST_FRAME, LAST2_FRAME);
                return set(LAST_FRAME, sym_.S(cdf_.uni_comp[CtxGold()][2]) ? GOLDEN_FRAME : LAST3_FRAME);
            }
            int a, k = ALTREF_FRAME;
            if (!sym_.S(cdf_.comp_ref[CtxLast12()][0])) a = sym_.S(cdf_.comp_ref[CtxLast()][1]) ? LAST2_FRAME : LAST_FRAME;
            else a = sym_.S(cdf_.comp_ref[CtxGold()][2]) ? GOLDEN_FRAME : LAST3_FRAME;
            if (!sym_.S(cdf_.comp_bwd[CtxBwd()][0])) k = sym_.S(cdf_.comp_bwd[CtxBwd1()][1]) ? ALTREF2_FRAME : BWDREF_FRAME;
            return set(a, k);
        }
        int a;
        if (sym_.S(cdf_.single_ref[CtxFwd()][0])) a = sym_.S(cdf_.single_ref[CtxBwd()][1]) ? static_cast<int>(ALTREF_FRAME) : sym_.S(cdf_.single_ref[CtxBwd1()][5]) ? ALTREF2_FRAME : BWDREF_FRAME;
        else if (sym_.S(cdf_.single_ref[CtxLast12()][2])) a = sym_.S(cdf_.single_ref[CtxGold()][4]) ? GOLDEN_FRAME : LAST3_FRAME;
        else a = sym_.S(cdf_.single_ref[CtxLast()][3]) ? LAST2_FRAME : LAST_FRAME;
        set(a, NONE);
    }
    static int ModeOf(int y, int list) {
        if (y < NEAREST_NEARESTMV) return y;
        static constexpr u8 kModes[8][2] = {{NEARESTMV, NEARESTMV}, {NEARMV, NEARMV}, {NEARESTMV, NEWMV}, {NEWMV, NEARESTMV}, {NEARMV, NEWMV}, {NEWMV, NEARMV}, {GLOBALMV, GLOBALMV}, {NEWMV, NEWMV}};
        return kModes[y - NEAREST_NEARESTMV][list];
    }
    void InterBlockInfo() {
        Block& b = *b_;
        ReadRefs();
        const bool comp = b.ref[1] > INTRA_FRAME;
        FindMvStack(comp);
        if (b.skip_mode) b.y_mode = NEAREST_NEARESTMV;
        else if (SegOn(SEG_SKIP) || SegOn(SEG_GLOBALMV)) b.y_mode = GLOBALMV;
        else if (comp) b.y_mode = static_cast<u8>(NEAREST_NEARESTMV + sym_.S(cdf_.comp_mode_kind[Compound_Mode_Ctx_Map[ref_ctx_ >> 1][std::min(new_ctx_, 4)]]));
        else if (!sym_.S(cdf_.new_mv[new_ctx_])) b.y_mode = NEWMV;
        else if (!sym_.S(cdf_.zero_mv[zero_ctx_])) b.y_mode = GLOBALMV;
        else b.y_mode = sym_.S(cdf_.ref_mv[ref_ctx_]) ? NEARMV : NEARESTMV;
        mv_idx_ = 0;
        const bool near = b.y_mode == NEARMV || b.y_mode == NEAR_NEARMV || b.y_mode == NEAR_NEWMV || b.y_mode == NEW_NEARMV;
        if (b.y_mode == NEWMV || b.y_mode == NEW_NEWMV || near) {
            mv_idx_ = near;
            for (int i = near; i < near + 2; ++i)
                if (found_ > i + 1) {
                    if (!sym_.S(cdf_.drl[drl_[i]])) { mv_idx_ = i; break; }
                    mv_idx_ = i + 1;
                }
        }
        AssignMv(comp);
        // a prediction mixed with one from within the picture
        if (!b.skip_mode && s_.interintra && !comp && size_ >= BLOCK_8X8 && size_ <= BLOCK_32X32) {
            const int g = Size_Group[size_] - 1;
            interintra_ = sym_.S(cdf_.inter_intra[g]);
            if (interintra_) {
                interintra_mode_ = sym_.S(cdf_.ii_mode[g]);
                b.ref[1] = INTRA_FRAME;
                wedge_interintra_ = sym_.S(cdf_.wedge_ii[size_]);
                if (wedge_interintra_) { wedge_index_ = sym_.S(cdf_.wedge_index[size_]); wedge_sign_ = 0; }
            }
        }
        ReadMotionMode(comp);
        ReadCompoundType(comp);
        if (h_.interp == 4) {
            const bool large = std::min(w4_, h4_) >= 2;
            const bool needs = b.skip_mode || b.motion_mode == LOCALWARP ? false
                               : large && b.y_mode == GLOBALMV          ? h_.gm_type[b.ref[0]] == TRANSLATION
                               : large && b.y_mode == GLOBAL_GLOBALMV   ? h_.gm_type[b.ref[0]] == TRANSLATION || h_.gm_type[b.ref[1]] == TRANSLATION
                                                                        : true;
            for (int dir = 0; dir < (s_.dual_filter ? 2 : 1); ++dir) {
                if (!needs) { b.interp[dir] = 0; continue; }
                int ctx = ((dir & 1) * 2 + (b.ref[1] > INTRA_FRAME)) * 4;
                const auto of = [&](const Block* n) { return n && (n->ref[0] == b.ref[0] || n->ref[1] == b.ref[0]) ? n->interp[dir] : 3; };
                const int l = of(left_), a = of(above_);
                ctx += l == a ? l : l == 3 ? a : a == 3 ? l : 3;
                b.interp[dir] = static_cast<u8>(sym_.S(cdf_.interp[ctx]));
            }
            if (!s_.dual_filter) b.interp[1] = b.interp[0];
        } else b.interp[0] = b.interp[1] = static_cast<u8>(h_.interp);
    }
    bool Scaled(int ref) const {
        const Frame& f = *j_.refs[static_cast<size_t>(ref - 1)];
        return f.up_w != h_.w || f.h != h_.h;
    }
    void ReadMotionMode(bool comp) {
        Block& b = *b_;
        if (b.skip_mode || !h_.switchable_motion || std::min(w4_, h4_) < 2) return;
        if (!h_.integer_mv && (b.y_mode == GLOBALMV || b.y_mode == GLOBAL_GLOBALMV) && h_.gm_type[b.ref[0]] > TRANSLATION) return;
        if (comp || b.ref[1] == INTRA_FRAME || !Overlappable()) return;
        FindWarpSamples();
        if (h_.integer_mv || !samples_ || !h_.warped || Scaled(b.ref[0])) b.motion_mode = static_cast<u8>(sym_.S(cdf_.obmc[size_]));
        else b.motion_mode = static_cast<u8>(sym_.S(cdf_.motion_mode[size_]));
    }
    bool Overlappable() {
        if (above_) for (int x = c_; x < std::min(h_.mi_cols, c_ + w4_); x += 2) if (At(r_ - 1, x | 1)->ref[0] > INTRA_FRAME) return true;
        if (left_) for (int y = r_; y < std::min(h_.mi_rows, r_ + h4_); y += 2) if (At(y | 1, c_ - 1)->ref[0] > INTRA_FRAME) return true;
        return false;
    }
    void ReadCompoundType(bool comp) {
        Block& b = *b_;
        b.comp_group = 0;
        b.compound_idx = 1;
        compound_type_ = COMPOUND_AVERAGE;
        if (b.skip_mode) return;
        if (!comp) { if (interintra_) compound_type_ = wedge_interintra_ ? COMPOUND_WEDGE : COMPOUND_INTRA; return; }
        const auto side = [](const Block* n, bool single, int ref, int own, int alt) { return !n ? 0 : !single ? own : ref == ALTREF_FRAME ? alt : 0; };
        if (s_.masked) {
            const int ctx = std::min(5, side(above_, above_single_, above_ref_[0], above_ ? above_->comp_group : 0, 3) + side(left_, left_single_, left_ref_[0], left_ ? left_->comp_group : 0, 3));
            b.comp_group = static_cast<u8>(sym_.S(cdf_.comp_group[ctx]));
        }
        if (!b.comp_group) {
            if (!s_.jnt) return;
            const int fwd = std::abs(Dist(s_, h_.order_hints[b.ref[0]], h_.order)), bck = std::abs(Dist(s_, h_.order_hints[b.ref[1]], h_.order));
            const int ctx = (fwd == bck ? 3 : 0) + side(above_, above_single_, above_ref_[0], above_ ? above_->compound_idx : 0, 1) + side(left_, left_single_, left_ref_[0], left_ ? left_->compound_idx : 0, 1);
            b.compound_idx = static_cast<u8>(sym_.S(cdf_.compound_idx[ctx]));
            compound_type_ = b.compound_idx ? COMPOUND_AVERAGE : COMPOUND_DISTANCE;
            return;
        }
        compound_type_ = Wedge_Bits[size_] ? sym_.S(cdf_.compound_type[size_]) : static_cast<int>(COMPOUND_DIFFWTD);
        if (compound_type_ == COMPOUND_WEDGE) { wedge_index_ = sym_.S(cdf_.wedge_index[size_]); wedge_sign_ = sym_.L(1); }
        else mask_type_ = sym_.L(1);
    }

    // ---- motion vectors ----
    int ReadMvPart(typename Cdfs::MvCdfs& m, int c) {
        const int sign = sym_.S(m.sign[c]), cls = sym_.S(m.cls[c]);
        int mag, fr = 3, hp = 1;
        if (!cls) {
            const int bit = sym_.S(m.class0_bit[c]);
            if (!h_.integer_mv) fr = sym_.S(m.class0_fr[c][bit]);
            if (h_.high_precision) hp = sym_.S(m.class0_hp[c]);
            mag = (bit << 3 | fr << 1 | hp) + 1;
        } else {
            int d = 0;
            for (int i = 0; i < cls; ++i) d |= sym_.S(m.bits[c][i]) << i;
            if (!h_.integer_mv) fr = sym_.S(m.fr[c]);
            if (h_.high_precision) hp = sym_.S(m.hp[c]);
            mag = (2 << (cls + 2)) + (d << 3 | fr << 1 | hp) + 1;
        }
        return sign ? -mag : mag;
    }
    void AssignMv(bool comp) {
        Block& b = *b_;
        for (int i = 0; i < 1 + comp; ++i) {
            Mv pred;
            int mode = NEWMV;
            if (b.intrabc) {
                pred = stack_[0][0];
                if (pred == Mv{}) pred = stack_[1][0];
                if (pred == Mv{}) {
                    const int n = s_.sb128 ? 32 : 16;
                    if (r_ - n < row0_) pred = {0, static_cast<i16>(-(n * 4 + 256) * 8)};
                    else pred = {static_cast<i16>(-(n * 4 * 8)), 0};
                }
            } else {
                mode = ModeOf(b.y_mode, i);
                if (mode == GLOBALMV) pred = global_[i];
                else pred = stack_[mode == NEARESTMV || (mode == NEWMV && found_ <= 1) ? 0 : mv_idx_][i];
            }
            if (mode == NEWMV) {
                auto& m = cdf_.mv[b.intrabc];
                const int joint = sym_.S(m.joint);
                if (joint & 2) pred.y = static_cast<i16>(pred.y + ReadMvPart(m, 0));
                if (joint & 1) pred.x = static_cast<i16>(pred.x + ReadMvPart(m, 1));
            }
            b.mv[i] = pred;
        }
    }
    void Lower(Mv& m) const {
        if (h_.high_precision) return;
        for (i16* v : {&m.y, &m.x}) {
            if (h_.integer_mv) { const int a = (std::abs(*v) + 3) >> 3; *v = static_cast<i16>(*v > 0 ? a << 3 : -(a << 3)); }
            else if (*v & 1) *v = static_cast<i16>(*v + (*v > 0 ? -1 : 1));
        }
    }
    Mv GlobalMv(int ref) const {
        Mv m;
        const int type = ref > INTRA_FRAME ? h_.gm_type[ref] : IDENTITY;
        if (type == IDENTITY) return m;
        const i32* const g = h_.gm[ref];
        if (type == TRANSLATION) m = {static_cast<i16>(g[0] >> 13), static_cast<i16>(g[1] >> 13)};
        else {
            const i64 x = c_ * 4 + w4_ * 2 - 1, y = r_ * 4 + h4_ * 2 - 1;
            const i64 xc = (i64{g[2]} - 65536) * x + g[3] * y + g[0], yc = g[4] * x + (i64{g[5]} - 65536) * y + g[1];
            if (h_.high_precision) m = {static_cast<i16>(Round2S(yc, 13)), static_cast<i16>(Round2S(xc, 13))};
            else m = {static_cast<i16>(Round2S(yc, 14) * 2), static_cast<i16>(Round2S(xc, 14) * 2)};
        }
        Lower(m);
        return m;
    }
    int Push(const Mv& a, const Mv& k, bool comp, int weight) { // where it is then; -1: nowhere
        for (int i = 0; i < found_; ++i) if (stack_[i][0] == a && (!comp || stack_[i][1] == k)) { weight_[i] += weight; return i; }
        if (found_ >= 8) return -1;
        stack_[found_][0] = a; stack_[found_][1] = k; weight_[found_] = weight;
        return found_++;
    }
    void AddRef(int r, int c, bool comp, int weight) {
        const Block& n = *At(r, c);
        if (!n.is_inter) return;
        const bool fresh = n.y_mode == NEWMV || n.y_mode == NEW_NEWMV || n.y_mode == NEAR_NEWMV || n.y_mode == NEW_NEARMV || n.y_mode == NEAREST_NEWMV || n.y_mode == NEW_NEARESTMV;
        const bool global = n.y_mode == GLOBALMV || n.y_mode == GLOBAL_GLOBALMV, large = std::min(W4(n.size), H4(n.size)) >= 2;
        if (!comp) {
            for (int k = 0; k < 2; ++k) {
                if (n.ref[k] != b_->ref[0]) continue;
                Mv m = global && large && b_->ref[0] > 0 && h_.gm_type[b_->ref[0]] > TRANSLATION ? global_[0] : n.mv[k];
                Lower(m);
                new_count_ += fresh;
                match_ = true;
                Push(m, {}, false, weight);
            }
            return;
        }
        if (n.ref[0] != b_->ref[0] || n.ref[1] != b_->ref[1]) return;
        Mv m[2] = {n.mv[0], n.mv[1]};
        for (int k = 0; k < 2; ++k) { if (n.y_mode == GLOBAL_GLOBALMV && h_.gm_type[b_->ref[k]] > TRANSLATION) m[k] = global_[k]; Lower(m[k]); }
        match_ = true;
        Push(m[0], m[1], true, weight);
        new_count_ += fresh;
    }
    void ScanRow(int dr, bool comp) {
        const int end = std::min(std::min(w4_, h_.mi_cols - c_), 16);
        int dc = 0;
        const bool far = dr < -1;
        if (far) { dr += r_ & 1; dc = 1 - (c_ & 1); }
        for (int i = 0; i < end;) {
            const int r = r_ + dr, c = c_ + dc + i;
            if (!Inside(r, c)) break;
            int n = std::min(w4_, W4(At(r, c)->size));
            if (far) n = std::max(2, n);
            if (w4_ >= 16) n = std::max(4, n);
            AddRef(r, c, comp, n * 2);
            i += n;
        }
    }
    void ScanCol(int dc, bool comp) {
        const int end = std::min(std::min(h4_, h_.mi_rows - r_), 16);
        int dr = 0;
        const bool far = dc < -1;
        if (far) { dr = 1 - (r_ & 1); dc += c_ & 1; }
        for (int i = 0; i < end;) {
            const int r = r_ + dr + i, c = c_ + dc;
            if (!Inside(r, c)) break;
            int n = std::min(h4_, H4(At(r, c)->size));
            if (far) n = std::max(2, n);
            if (h4_ >= 16) n = std::max(4, n);
            AddRef(r, c, comp, n * 2);
            i += n;
        }
    }
    void ScanPoint(int dr, int dc, bool comp) {
        const int r = r_ + dr, c = c_ + dc;
        if (Inside(r, c) && c < h_.mi_cols && At(r, c)) AddRef(r, c, comp, 4);
    }
    Mv Project(const Projected& p, int ref) const {
        const int num = Clip3(-31, 31, Dist(s_, h_.order, h_.order_hints[ref])), den = std::min<int>(31, p.offset);
        const auto one = [&](int v) { return static_cast<i16>(Clip3(-16383, 16383, static_cast<int>(Round2S(i64{v} * num * Div_Mult[den], 14)))); };
        return {one(p.mv.y), one(p.mv.x)};
    }
    Projected projected_;   // what Temporal found last for this block, and where in the stack it is
    int projected_at_ = -1;
    void Temporal(int dr, int dc, bool comp) {
        const int r = (r_ + dr) | 1, c = (c_ + dc) | 1;
        if (!Inside(r, c)) return;
        const bool here = !dr && !dc;
        if (here) zero_ctx_ = 1;
        const Projected& p = j_.field[static_cast<size_t>(r >> 1) * static_cast<size_t>(j_.stride4 >> 1) + static_cast<size_t>(c >> 1)];
        if (!p.offset) return;
        if (p.offset == projected_.offset && p.mv == projected_.mv) { if (projected_at_ >= 0) weight_[projected_at_] += 2; return; } // (as the one before, mostly)
        Mv m[2];
        bool off = false;
        for (int k = 0; k < 1 + comp; ++k) {
            m[k] = Project(p, b_->ref[k]);
            Lower(m[k]);
            off |= std::abs(m[k].y - global_[k].y) >= 16 || std::abs(m[k].x - global_[k].x) >= 16;
        }
        if (here) zero_ctx_ = off;
        projected_ = p;
        projected_at_ = Push(m[0], m[1], comp, 2);
    }
    void SortStack(int start, int end) {
        while (end > start) {
            int last = start;
            for (int i = start + 1; i < end; ++i)
                if (weight_[i - 1] < weight_[i]) { std::swap(weight_[i - 1], weight_[i]); std::swap(stack_[i - 1], stack_[i]); last = i; }
            end = last;
        }
    }
    void FindMvStack(bool comp) {
        found_ = 0; new_count_ = 0;
        const Block& b = *b_;
        global_[0] = GlobalMv(b.ref[0]);
        global_[1] = comp ? GlobalMv(b.ref[1]) : Mv{};
        bool above = false, left = false;
        const auto take = [&](bool& to) { to |= match_; match_ = false; };
        match_ = false;
        ScanRow(-1, comp); take(above);
        ScanCol(-1, comp); take(left);
        if (std::max(w4_, h4_) <= 16) ScanPoint(-1, w4_, comp);
        take(above);
        const int close = above + left, nearest = found_, fresh = new_count_;
        for (int i = 0; i < nearest; ++i) weight_[i] += 640;
        zero_ctx_ = 0;
        if (h_.use_ref_mvs) {
            projected_.offset = 0;
            const int sw = w4_ >= 16 ? 4 : 2, sh = h4_ >= 16 ? 4 : 2;
            for (int y = 0; y < std::min(h4_, 16); y += sh) for (int x = 0; x < std::min(w4_, 16); x += sw) Temporal(y, x, comp);
            if (h4_ >= 2 && h4_ < 16 && w4_ >= 2 && w4_ < 16) {
                const int at[3][2] = {{h4_, -2}, {h4_, w4_}, {h4_ - 2, w4_}};
                for (const auto& d : at) { const int r = (r_ & 15) + d[0], c = (c_ & 15) + d[1]; if (r >= 0 && r < 16 && c >= 0 && c < 16) Temporal(d[0], d[1], comp); }
            }
        }
        ScanPoint(-1, -1, comp); take(above);
        ScanRow(-3, comp); take(above);
        ScanCol(-3, comp); take(left);
        if (h4_ > 1) ScanRow(-5, comp);
        take(above);
        if (w4_ > 1) ScanCol(-5, comp);
        take(left);
        const int total = above + left;
        SortStack(0, nearest);
        SortStack(nearest, found_);
        if (found_ < 2) ExtraSearch(comp);
        for (int i = 0; i < found_; ++i) drl_[i] = i + 1 < found_ ? (weight_[i] >= 640 ? weight_[i + 1] < 640 : 2) : 0;
        const int by = 128 + h4_ * 32, bx = 128 + w4_ * 32;
        const int top = -(r_ * 32) - by, bottom = (h_.mi_rows - h4_ - r_) * 32 + by, lft = -(c_ * 32) - bx, right = (h_.mi_cols - w4_ - c_) * 32 + bx;
        for (int i = 0; i < found_; ++i) for (int k = 0; k < 1 + comp; ++k) stack_[i][k] = {static_cast<i16>(Clip3(top, bottom, stack_[i][k].y)), static_cast<i16>(Clip3(lft, right, stack_[i][k].x))};
        if (!close) { new_ctx_ = std::min(total, 1); ref_ctx_ = total; }
        else if (close == 1) { new_ctx_ = 3 - std::min(fresh, 1); ref_ctx_ = 2 + total; }
        else { new_ctx_ = 5 - std::min(fresh, 1); ref_ctx_ = 5; }
    }
    void ExtraSearch(bool comp) {
        Mv same[2][2], other[2][2];
        int ns[2] = {}, no[2] = {};
        const int n = std::min(std::min(std::min(16, w4_), h_.mi_cols - c_), std::min(std::min(16, h4_), h_.mi_rows - r_));
        for (int pass = 0; pass < 2; ++pass)
            for (int i = 0; i < n && found_ < 2;) {
                const int r = pass ? r_ + i : r_ - 1, c = pass ? c_ - 1 : c_ + i;
                if (!Inside(r, c)) break;
                const Block& q = *At(r, c);
                for (int k = 0; k < 2; ++k) {
                    const int ref = q.ref[k];
                    if (ref <= INTRA_FRAME) continue;
                    if (comp) {
                        for (int l = 0; l < 2; ++l) {
                            Mv m = q.mv[k];
                            if (ref == b_->ref[l] && ns[l] < 2) same[l][ns[l]++] = m;
                            else if (no[l] < 2) { if (h_.sign_bias[ref] != h_.sign_bias[b_->ref[l]]) m = {static_cast<i16>(-m.y), static_cast<i16>(-m.x)}; other[l][no[l]++] = m; }
                        }
                    } else {
                        Mv m = q.mv[k];
                        if (h_.sign_bias[ref] != h_.sign_bias[b_->ref[0]]) m = {static_cast<i16>(-m.y), static_cast<i16>(-m.x)};
                        int at = 0;
                        while (at < found_ && !(stack_[at][0] == m)) ++at;
                        if (at == found_) { stack_[at][0] = m; weight_[at] = 2; ++found_; }
                    }
                }
                i += pass ? H4(q.size) : W4(q.size);
            }
        if (!comp) { for (int i = found_; i < 2; ++i) stack_[i][0] = global_[0]; return; }
        Mv all[2][2];
        for (int l = 0; l < 2; ++l) {
            int k = 0;
            for (int i = 0; i < ns[l]; ++i) all[k++][l] = same[l][i];
            for (int i = 0; i < no[l] && k < 2; ++i) all[k++][l] = other[l][i];
            while (k < 2) all[k++][l] = global_[l];
        }
        if (found_ == 1) {
            const int k = all[0][0] == stack_[0][0] && all[0][1] == stack_[0][1];
            stack_[1][0] = all[k][0]; stack_[1][1] = all[k][1];
            weight_[1] = 2;
            found_ = 2;
        } else for (int i = 0; i < 2; ++i) { stack_[i][0] = all[i][0]; stack_[i][1] = all[i][1]; weight_[i] = 2; found_ = i + 1; }
    }
    void FindWarpSamples() {
        samples_ = scanned_ = 0;
        bool tl = true, tr = true;
        if (above_) {
            const int sw = W4(above_->size);
            if (w4_ <= sw) {
                const int off = -(c_ & (sw - 1));
                if (off < 0) tl = false;
                if (off + sw > w4_) tr = false;
                AddSample(-1, 0);
            } else for (int i = 0; i < std::min(w4_, h_.mi_cols - c_);) { const int n = std::min(w4_, W4(At(r_ - 1, c_ + i)->size)); AddSample(-1, i); i += n; }
        }
        if (left_) {
            const int sh = H4(left_->size);
            if (h4_ <= sh) { if (r_ & (sh - 1)) tl = false; AddSample(0, -1); }
            else for (int i = 0; i < std::min(h4_, h_.mi_rows - r_);) { const int n = std::min(h4_, H4(At(r_ + i, c_ - 1)->size)); AddSample(i, -1); i += n; }
        }
        if (tl) AddSample(-1, -1);
        if (tr && std::max(w4_, h4_) <= 16) AddSample(-1, w4_);
        if (!samples_ && scanned_) samples_ = 1;
    }
    void AddSample(int dr, int dc) {
        if (scanned_ >= 8) return;
        const int r = r_ + dr, c = c_ + dc;
        if (!Inside(r, c) || c >= h_.mi_cols || !At(r, c)) return;
        const Block& n = *At(r, c);
        if (n.ref[0] != b_->ref[0] || n.ref[1] != NONE) return;
        const int cw = W4(n.size), ch = H4(n.size), y = (r & ~(ch - 1)) * 4 + ch * 2 - 1, x = (c & ~(cw - 1)) * 4 + cw * 2 - 1;
        const bool ok = std::abs(n.mv[0].y - b_->mv[0].y) + std::abs(n.mv[0].x - b_->mv[0].x) <= Clip3(16, 112, 4 * std::max(w4_, h4_));
        ++scanned_;
        if (!ok && scanned_ > 1) return;
        int* const q = sample_[samples_];
        q[0] = y * 8; q[1] = x * 8; q[2] = y * 8 + n.mv[0].y; q[3] = x * 8 + n.mv[0].x;
        samples_ += ok;
    }
    void EstimateWarp() { // 7.11.3.8
        i64 A[2][2] = {}, Bx[2] = {}, By[2] = {};
        const int my = r_ * 4 + h4_ * 2 - 1, mx = c_ * 4 + w4_ * 2 - 1, suy = my * 8, sux = mx * 8, duy = suy + b_->mv[0].y, dux = sux + b_->mv[0].x;
        const auto product = [](int a, int b) { return ((a * b) >> 2) + (a + b); };
        for (int i = 0; i < samples_; ++i) {
            const int sy = sample_[i][0] - suy, sx = sample_[i][1] - sux, dy = sample_[i][2] - duy, dx = sample_[i][3] - dux;
            if (std::abs(sx - dx) >= 256 || std::abs(sy - dy) >= 256) continue;
            A[0][0] += product(sx, sx) + 8; A[0][1] += product(sx, sy) + 4; A[1][1] += product(sy, sy) + 8;
            Bx[0] += product(sx, dx) + 8; Bx[1] += product(sy, dx) + 4;
            By[0] += product(sx, dy) + 4; By[1] += product(sy, dy) + 8;
        }
        const i64 det = A[0][0] * A[1][1] - A[0][1] * A[0][1];
        local_ok_ = det != 0;
        if (!local_ok_) return;
        int shift, factor;
        Divisor(det, shift, factor);
        shift -= 16;
        i64 f = factor;
        if (shift < 0) { f = f * (i64{1} << -shift); shift = 0; }
        const auto scaled = [&](i64 v) { // (the products need more than 64 bits)
            const __int128 q = static_cast<__int128>(v) * f, half = shift ? static_cast<__int128>(1) << (shift - 1) : 0;
            return static_cast<i64>(q >= 0 ? (q + half) >> shift : -((-q + half) >> shift));
        };
        const auto nondiag = [&](i64 v) { return static_cast<i32>(std::clamp<i64>(scaled(v), -8191, 8191)); };
        const auto diag = [&](i64 v) { return static_cast<i32>(std::clamp<i64>(scaled(v), 65536 - 8191, 65536 + 8191)); };
        local_[2] = diag(A[1][1] * Bx[0] - A[0][1] * Bx[1]);
        local_[3] = nondiag(-A[0][1] * Bx[0] + A[0][0] * Bx[1]);
        local_[4] = nondiag(A[1][1] * By[0] - A[0][1] * By[1]);
        local_[5] = diag(-A[0][1] * By[0] + A[0][0] * By[1]);
        const i64 vx = i64{b_->mv[0].x} * 8192 - (i64{mx} * (local_[2] - 65536) + i64{my} * local_[3]), vy = i64{b_->mv[0].y} * 8192 - (i64{mx} * local_[4] + i64{my} * (local_[5] - 65536));
        local_[0] = static_cast<i32>(std::clamp<i64>(vx, -(1 << 23), (1 << 23) - 1));
        local_[1] = static_cast<i32>(std::clamp<i64>(vy, -(1 << 23), (1 << 23) - 1));
        local_ok_ = ShearOf(local_).valid;
    }

    // ---- prediction from other pictures (7.11.3) ----
    void Predict() {
        for (int p = 0; p < (chroma_ ? 3 : 1); ++p) {
            const int sx = Sx(p), sy = Sy(p), size = SubSize(size_, sx, sy), pw = 4 * W4(size), ph = 4 * H4(size), x0 = (c_ >> sx) * 4, y0 = (r_ >> sy) * 4;
            if (interintra_) {
                static constexpr u8 kModes[4] = {DC_PRED, V_PRED, H_PRED, SMOOTH_PRED};
                const int mask = s_.sb128 ? 31 : 15, br = (r_ & mask) >> sy, bc = (c_ & mask) >> sx;
                PredictIntra(p, x0, y0, avail_l_[p > 0], avail_u_[p > 0], decoded_[p][br][bc + W4(size) + 1], decoded_[p][br + H4(size) + 1][bc], kModes[interintra_mode_], FloorLog2(static_cast<u32>(pw)), FloorLog2(static_cast<u32>(ph)));
            }
            // a chroma block of several small luma blocks: each brings its own part, if all of them are from other pictures
            const int cr = (r_ >> sy) << sy, cc = (c_ >> sx) << sx;
            const bool small = p && (cr != r_ || cc != c_);
            bool own = !small;
            if (small) for (int y = cr; y <= r_; ++y) for (int x = cc; x <= c_; ++x) own |= At(y, x)->ref[0] == INTRA_FRAME;
            if (own) { PredictInter(p, x0, y0, pw, ph, *b_); continue; }
            const int w = (w4_ * 4) >> sx, h = (h4_ * 4) >> sy;
            for (int y = 0, r = cr; y < ph; y += h, ++r) for (int x = 0, c = cc; x < pw; x += w, ++c) PredictInter(p, x0 + x, y0 + y, w, h, *At(r, c));
        }
    }
    // Where the source of a block is: the plane's samples from the place wanted, with enough of them around (copied and continued past the edges when need be).
    const P* Source(const P* base, ptrdiff_t stride, int lastx, int lasty, int x, int y, int w, int h, P* room, ptrdiff_t& out_stride) {
        if (x >= 0 && y >= 0 && x + w - 1 <= lastx && y + h - 1 <= lasty) { out_stride = stride; return base + y * stride + x; }
        for (int i = 0; i < h; ++i) {
            const P* const row = base + Clip3(0, lasty, y + i) * stride;
            P* const o = room + i * kRoom;
            const int before = Clip3(0, w, -x), after = Clip3(0, w - before, x + w - 1 - lastx);
            for (int k = 0; k < before; ++k) o[k] = row[0];
            const int from = std::clamp(x + before, 0, lastx);
            if (w - before - after > 0) std::memcpy(o + before, row + from, static_cast<size_t>(w - before - after) * sizeof(P));
            for (int k = w - after; k < w; ++k) o[k] = row[lastx];
        }
        out_stride = kRoom;
        return room;
    }
    struct Ref { const P* base; ptrdiff_t stride; int lastx, lasty; int xs, ys; Frame* f; };
    Ref RefOf(int p, int ref) {
        Ref r;
        const int sx = Sx(p), sy = Sy(p);
        if (b_->intrabc) {
            r = {reinterpret_cast<const P*>(j_.cur[p].at), j_.cur[p].stride, ((h_.mi_cols * 4 + sx) >> sx) - 1, ((h_.mi_rows * 4 + sy) >> sy) - 1, 1 << 14, 1 << 14, nullptr};
            return r;
        }
        Frame& f = *j_.refs[static_cast<size_t>(ref - 1)];
        r = {reinterpret_cast<const P*>(f.plane[p].at), f.plane[p].stride, ((f.up_w + sx) >> sx) - 1, ((f.h + sy) >> sy) - 1, ((f.up_w << 14) + h_.w / 2) / h_.w, ((f.h << 14) + h_.h / 2) / h_.h, &f};
        return r;
    }
    static const i16* Taps(int kind, int n, int frac) { return frac ? Subpel_Filters[n <= 4 ? (kind == 0 || kind == 2 ? 4 : kind == 1 ? 5 : kind) : kind][frac] : nullptr; }
    // The motion compensated block (7.11.3.3 and 4), into 16-bit words, or straight into the picture (`put`).
    void Compensate(int p, const Ref& ref, const Mv& mv, const Block& from, int x, int y, int w, int h, int round1, i16* out, P* put, ptrdiff_t putstride) {
        const int sx = Sx(p), sy = Sy(p), round0 = s_.bit_depth == 12 ? 5 : 3;
        const i64 ox = (i64{x} << 4) + ((2 * mv.x) >> sx) + 8, oy = (i64{y} << 4) + ((2 * mv.y) >> sy) + 8;
        const int px = static_cast<int>(Round2S(ox * ref.xs - (8 << 14), 8)) + 32, py = static_cast<int>(Round2S(oy * ref.ys - (8 << 14), 8)) + 32;
        const int stepx = static_cast<int>(Round2S(ref.xs, 4)), stepy = static_cast<int>(Round2S(ref.ys, 4));
        ptrdiff_t stride;
        if (stepx == 1024 && stepy == 1024) {
            const int ix = px >> 10, iy = py >> 10;
            if (ref.f) ref.f->WaitFor((std::max(0, iy + h + 4) << sy) + 1);
            const i16* const fx = Taps(from.interp[1], w, px >> 6 & 15);
            const i16* const fy = Taps(from.interp[0], h, py >> 6 & 15);
            const P* s = Source(ref.base, ref.stride, ref.lastx, ref.lasty, ix - 3, iy - 3, w + 8, h + 7, room_, stride);
            s += 3 * stride + 3;
            if (put) d_.predict_put(s, stride, w, h, fx, fy, round0, round1, put, putstride, max_);
            else d_.predict(s, stride, w, h, fx, fy, round0, round1, out);
            return;
        }
        // another size
        const int rows = (((h - 1) * stepy + (1 << 10) - 1) >> 10) + 8, x0 = (px >> 10) - 3, y0 = (py >> 10) - 3, cols = (((w - 1) * stepx + (px & 1023)) >> 10) + 8;
        if (ref.f) ref.f->WaitFor((std::max(0, y0 + rows) << sy) + 1);
        const P* const s = Source(ref.base, ref.stride, ref.lastx, ref.lasty, x0, y0, cols, rows, room_, stride);
        const auto kind = [](int k, int n) { return n <= 4 ? (k == 0 || k == 2 ? 4 : k == 1 ? 5 : k) : k; };
        const auto& hx = Subpel_Filters[kind(from.interp[1], w)];
        const auto& hy = Subpel_Filters[kind(from.interp[0], h)];
        for (int r = 0; r < rows; ++r)
            for (int c = 0; c < w; ++c) {
                const int q = (px & 1023) + stepx * c;
                int v = 1 << round0 >> 1;
                for (int t = 0; t < 8; ++t) v += hx[q >> 6 & 15][t] * s[r * stride + (q >> 10) + t];
                scaled_[r * 128 + c] = static_cast<i16>(v >> round0);
            }
        i16* const o = put ? pred_[2] : out;
        for (int r = 0; r < h; ++r)
            for (int c = 0; c < w; ++c) {
                const int q = (py & 1023) + stepy * r;
                int v = 1 << round1 >> 1;
                for (int t = 0; t < 8; ++t) v += hy[q >> 6 & 15][t] * scaled_[((q >> 10) + t) * 128 + c];
                o[r * kPredStride + c] = static_cast<i16>(v >> round1);
            }
        if (put) d_.put(o, w, h, put, putstride, max_);
    }
    void Warp(int p, const Ref& ref, const i32* m, int x, int y, int w, int h, int round1, i16* out) { // 7.11.3.5
        const Shear k = ShearOf(m);
        const int sx = Sx(p), sy = Sy(p), round0 = s_.bit_depth == 12 ? 5 : 3;
        for (int i8 = 0; i8 < h; i8 += 8)
            for (int j8 = 0; j8 < w; j8 += 8) {
                const i64 srcx = (x + j8 + 4) << sx, srcy = (y + i8 + 4) << sy;
                const i64 dx = (m[2] * srcx + m[3] * srcy + m[0]) >> sx, dy = (m[4] * srcx + m[5] * srcy + m[1]) >> sy;
                const int ix = static_cast<int>(dx >> 16), fx = static_cast<int>(dx & 65535), iy = static_cast<int>(dy >> 16), fy = static_cast<int>(dy & 65535);
                if (ref.f) ref.f->WaitFor((std::max(0, iy + 9) << sy) + 1);
                ptrdiff_t stride;
                const P* const s = Source(ref.base, ref.stride, ref.lastx, ref.lasty, ix - 7, iy - 7, 15, 15, room_, stride);
                int mid[15][8];
                for (int a = -7; a < 8; ++a)
                    for (int b = -4; b < 4; ++b) {
                        const ::nexus::i8* const f = Warped_Filters[((fx + k.alpha * b + k.beta * a + 512) >> 10) + 64];
                        int v = 1 << round0 >> 1;
                        for (int t = 0; t < 8; ++t) v += f[t] * s[(a + 7) * stride + b + 4 + t];
                        mid[a + 7][b + 4] = v >> round0;
                    }
                for (int a = -4; a < 4; ++a)
                    for (int b = -4; b < 4; ++b) {
                        const ::nexus::i8* const f = Warped_Filters[((fy + k.gamma * b + k.delta * a + 512) >> 10) + 64];
                        int v = 1 << round1 >> 1;
                        for (int t = 0; t < 8; ++t) v += f[t] * mid[a + 4 + t][b + 4];
                        out[(i8 + a + 4) * kPredStride + j8 + b + 4] = static_cast<i16>(v >> round1);
                    }
            }
    }
    void PredictInter(int p, int x, int y, int w, int h, const Block& from) {
        const bool comp = from.ref[1] > INTRA_FRAME;
        const int round0 = s_.bit_depth == 12 ? 5 : 3, round1 = comp ? 7 : s_.bit_depth == 12 ? 9 : 11, post = 14 - round0 - round1, sx = Sx(p), sy = Sy(p);
        P* const d = Cur(p, x, y);
        const ptrdiff_t ds = Stride(p);
        const bool straight = !comp && !interintra_;
        for (int k = 0; k < 1 + comp; ++k) {
            const Ref ref = RefOf(p, from.ref[k]);
            const i32* m = nullptr;
            if (w >= 8 && h >= 8 && !h_.integer_mv && !b_->intrabc) {
                if (b_->motion_mode == LOCALWARP && local_ok_) m = local_;
                else if ((b_->y_mode == GLOBALMV || b_->y_mode == GLOBAL_GLOBALMV) && h_.gm_type[from.ref[k]] > TRANSLATION && !Scaled(from.ref[k]) && ShearOf(h_.gm[from.ref[k]]).valid) m = h_.gm[from.ref[k]];
            }
            if (m) { Warp(p, ref, m, x, y, w, h, round1, pred_[k]); if (straight) d_.put(pred_[0], w, h, d, ds, max_); }
            else Compensate(p, ref, from.mv[k], from, x, y, w, h, round1, pred_[k], straight ? d : nullptr, ds);
        }
        if (comp && compound_type_ == COMPOUND_AVERAGE) d_.average(pred_[0], pred_[1], w, h, 1, 1, 1 + post, d, ds, max_);
        else if (comp && compound_type_ == COMPOUND_DISTANCE) {
            int dist[2];
            for (int k = 0; k < 2; ++k) dist[k] = Clip3(0, 31, std::abs(Dist(s_, h_.order_hints[from.ref[k]], h_.order)));
            const int d0 = dist[1], d1 = dist[0], order = d0 <= d1;
            int i = 3;
            if (d0 && d1) for (i = 0; i < 3; ++i) { const int a = d0 * Quant_Dist_Weight[i][order], c = d1 * Quant_Dist_Weight[i][1 - order]; if (order ? a > c : a < c) break; }
            d_.average(pred_[0], pred_[1], w, h, Quant_Dist_Lookup[i][order], Quant_Dist_Lookup[i][1 - order], 4 + post, d, ds, max_);
        } else if (!straight) {
            const u8* mask = mask_;
            ptrdiff_t ms = kPredStride;
            int mx = sx, my = sy;
            if (compound_type_ == COMPOUND_WEDGE) { mask = Wedges::Of().At(size_, wedge_sign_, wedge_index_); ms = 32; }
            else if (compound_type_ == COMPOUND_INTRA) {
                mx = my = 0;
                const int scale = 128 / std::max(h, w);
                for (int r = 0; r < h; ++r) for (int c = 0; c < w; ++c) mask_[r * kPredStride + c] = interintra_mode_ == 1 ? Ii_Weights_1d[r * scale] : interintra_mode_ == 2 ? Ii_Weights_1d[c * scale] : interintra_mode_ == 3 ? Ii_Weights_1d[std::min(r, c) * scale] : 32;
            } else if (!p) { // by how far the two are apart
                const int sh = s_.bit_depth - 8 + post;
                for (int r = 0; r < h; ++r)
                    for (int c = 0; c < w; ++c) {
                        const int diff = (std::abs(pred_[0][r * kPredStride + c] - pred_[1][r * kPredStride + c]) + (1 << sh >> 1)) >> sh, v = std::min(64, 38 + diff / 16);
                        mask_[r * kPredStride + c] = static_cast<u8>(mask_type_ ? 64 - v : v);
                    }
            }
            if (interintra_) {
                d_.put(pred_[0], w, h, blend_, kPredStride, max_);
                d_.blend(d, ds, blend_, kPredStride, mask, ms, mx, my, w, h);
            } else d_.masked(pred_[0], pred_[1], mask, ms, mx, my, w, h, 6 + post, d, ds, max_);
        }
        if (b_->motion_mode == OBMC) Overlap(p, w, h);
    }
    void Overlap(int p, int w, int h) { // 7.11.3.9
        static constexpr const u8* kMasks[6] = {nullptr, Obmc_Mask_2, Obmc_Mask_4, Obmc_Mask_8, Obmc_Mask_16, Obmc_Mask_32};
        const int sx = Sx(p), sy = Sy(p), round1 = s_.bit_depth == 12 ? 9 : 11;
        if (above_ && SubSize(size_, sx, sy) >= BLOCK_8X8)
            for (int x4 = c_, n = 0; n < std::min<int>(4, Mi_Width_Log2[size_]) && x4 < std::min(h_.mi_cols, c_ + w4_);) {
                const Block& q = *At(r_ - 1, x4 | 1);
                const int step = Clip3(2, 16, W4(q.size));
                if (q.ref[0] > INTRA_FRAME) {
                    ++n;
                    const int pw = std::min(w, (step * 4) >> sx), ph = std::min(h >> 1, 32 >> sy), x = (x4 * 4) >> sx, y = (r_ * 4) >> sy;
                    Compensate(p, RefOf(p, q.ref[0]), q.mv[0], q, x, y, pw, ph, round1, pred_[1], blend_, kPredStride);
                    d_.blend_rows(Cur(p, x, y), Stride(p), blend_, kPredStride, kMasks[FloorLog2(static_cast<u32>(ph))], pw, ph);
                }
                x4 += step;
            }
        if (left_)
            for (int y4 = r_, n = 0; n < std::min<int>(4, Mi_Height_Log2[size_]) && y4 < std::min(h_.mi_rows, r_ + h4_);) {
                const Block& q = *At(y4 | 1, c_ - 1);
                const int step = Clip3(2, 16, H4(q.size));
                if (q.ref[0] > INTRA_FRAME) {
                    ++n;
                    const int pw = std::min(w >> 1, 32 >> sx), ph = std::min(h, (step * 4) >> sy), x = (c_ * 4) >> sx, y = (y4 * 4) >> sy;
                    Compensate(p, RefOf(p, q.ref[0]), q.mv[0], q, x, y, pw, ph, round1, pred_[1], blend_, kPredStride);
                    d_.blend_columns(Cur(p, x, y), Stride(p), blend_, kPredStride, kMasks[FloorLog2(static_cast<u32>(pw))], pw, ph);
                }
                y4 += step;
            }
    }

    // ---- prediction from the picture itself (7.11.2) ----
    bool SmoothSides(int p) {
        const auto smooth = [&](const Block* n) {
            if (!n) return false;
            if (p && n->ref[0] > INTRA_FRAME) return false;
            const int m = p ? n->uv_mode : n->y_mode;
            return m == SMOOTH_PRED || m == SMOOTH_V_PRED || m == SMOOTH_H_PRED;
        };
        bool r = false;
        if (avail_u_[p > 0]) { int y = r_ - 1, x = c_; if (p) { if (s_.sx && !(c_ & 1)) ++x; if (s_.sy && r_ & 1) --y; } r |= smooth(At(y, x)); }
        if (avail_l_[p > 0]) { int y = r_, x = c_ - 1; if (p) { if (s_.sx && c_ & 1) --x; if (s_.sy && !(r_ & 1)) ++y; } r |= smooth(At(y, x)); }
        return r;
    }
    static int EdgeStrength(int wh, bool smooth, int d) {
        d = std::abs(d);
        if (!smooth) {
            if (wh <= 8) return d >= 56;
            if (wh <= 16) return d >= 40;
            if (wh <= 24) return d >= 32 ? 3 : d >= 16 ? 2 : d >= 8;
            if (wh <= 32) return d >= 32 ? 3 : d >= 4 ? 2 : 1;
            return 3;
        }
        if (wh <= 8) return d >= 64 ? 2 : d >= 40;
        if (wh <= 16) return d >= 48 ? 2 : d >= 20;
        if (wh <= 24) return d >= 4 ? 3 : 0;
        return 3;
    }
    static void FilterEdge(P* e, int n, int strength) { // e[0] is the corner
        if (!strength) return;
        P t[130];
        std::memcpy(t, e, static_cast<size_t>(n) * sizeof(P));
        const u8* const k = Intra_Edge_Kernel[strength - 1];
        for (int i = 1; i < n; ++i) {
            int s = 8;
            for (int q = 0; q < 5; ++q) s += k[q] * t[Clip3(0, n - 1, i - 2 + q)];
            e[i] = static_cast<P>(s >> 4);
        }
    }
    void Upsample(P* b, int n) { // b[-1..n-1] becomes b[-2..2n-2]
        P d[64 + 3];
        d[0] = b[-1];
        for (int i = -1; i < n; ++i) d[i + 2] = b[i];
        d[n + 2] = b[n - 1];
        b[-2] = d[0];
        for (int i = 0; i < n; ++i) {
            b[2 * i - 1] = static_cast<P>(Clip3(0, max_, (-d[i] + 9 * d[i + 1] + 9 * d[i + 2] - d[i + 3] + 8) >> 4));
            b[2 * i] = d[i + 2];
        }
    }
    void PredictIntra(int p, int x, int y, bool have_left, bool have_above, bool have_ar, bool have_bl, int mode, int lw, int lh) {
        const int w = 1 << lw, h = 1 << lh, maxx = ((h_.mi_cols * 4) >> Sx(p)) - 1, maxy = ((h_.mi_rows * 4) >> Sy(p)) - 1;
        const ptrdiff_t st = Stride(p);
        P* const d = Cur(p, x, y);
        P above_room[288], left_room[288];
        P* const above = above_room + 16;
        P* const left = left_room + 16;
        const int n = w + h;
        const int mid = 1 << (s_.bit_depth - 1);
        if (have_above) {
            const int limit = std::min(maxx, x + (have_ar ? 2 * w : w) - 1) - x + 1, take = std::min(n, limit);
            std::memcpy(above, d - st, static_cast<size_t>(take) * sizeof(P));
            for (int i = take; i < n; ++i) above[i] = above[take - 1];
        } else std::fill(above, above + n, static_cast<P>(have_left ? d[-1] : mid - 1));
        if (have_left) {
            const int limit = std::min(maxy, y + (have_bl ? 2 * h : h) - 1) - y + 1, take = std::min(n, limit);
            for (int i = 0; i < take; ++i) left[i] = d[i * st - 1];
            for (int i = take; i < n; ++i) left[i] = left[take - 1];
        } else std::fill(left, left + n, static_cast<P>(have_above ? d[-st] : mid + 1));
        above[-1] = left[-1] = static_cast<P>(have_above && have_left ? d[-st - 1] : have_above ? d[-st] : have_left ? d[-1] : mid);
        const auto row = [&](int i) { return d + i * st; };
        if (!p && use_filter_intra_ && !b_->is_inter) {
            for (int y2 = 0; y2 < h; y2 += 2)
                for (int x4 = 0; x4 < w; x4 += 4) {
                    int q[7];
                    for (int i = 0; i < 5; ++i) q[i] = !y2 ? above[x4 + i - 1] : !x4 && !i ? left[y2 - 1] : row(y2 - 1)[x4 + i - 1];
                    for (int i = 5; i < 7; ++i) q[i] = !x4 ? left[y2 + i - 5] : row(y2 + i - 5)[x4 - 1];
                    for (int k = 0; k < 8; ++k) {
                        int v = 0;
                        for (int i = 0; i < 7; ++i) v += Intra_Filter_Taps[filter_mode_][k][i] * q[i];
                        row(y2 + (k >> 2))[x4 + (k & 3)] = static_cast<P>(Clip3(0, max_, static_cast<int>(Round2S(v, 4))));
                    }
                }
            return;
        }
        if (mode >= V_PRED && mode <= D67_PRED) { Directional(p, x, y, have_left, have_above, mode, w, h, maxx, maxy, above, left, d, st); return; }
        if (mode == DC_PRED) {
            int v = mid;
            if (have_left || have_above) {
                u32 sum = 0, c = 0;
                if (have_left) { for (int i = 0; i < h; ++i) sum += left[i]; c += static_cast<u32>(h); }
                if (have_above) { for (int i = 0; i < w; ++i) sum += above[i]; c += static_cast<u32>(w); }
                v = static_cast<int>((sum + (c >> 1)) / c);
            }
            for (int i = 0; i < h; ++i) std::fill(row(i), row(i) + w, static_cast<P>(v));
            return;
        }
        if (mode == PAETH_PRED) {
            const int tl = above[-1];
            for (int i = 0; i < h; ++i) {
                P* const o = row(i);
                const int l = left[i];
                for (int k = 0; k < w; ++k) {
                    const int a = above[k], base = a + l - tl, dl = std::abs(base - l), da = std::abs(base - a), dt = std::abs(base - tl);
                    o[k] = static_cast<P>(dl <= da && dl <= dt ? l : da <= dt ? a : tl);
                }
            }
            return;
        }
        const u8* const wx = kSmooth[lw];
        const u8* const wy = kSmooth[lh];
        const int bottom = left[h - 1], right = above[w - 1];
        for (int i = 0; i < h; ++i) {
            P* const o = row(i);
            const int l = left[i], q = wy[i];
            if (mode == SMOOTH_PRED) for (int k = 0; k < w; ++k) o[k] = static_cast<P>((q * above[k] + (256 - q) * bottom + wx[k] * l + (256 - wx[k]) * right + 256) >> 9);
            else if (mode == SMOOTH_V_PRED) for (int k = 0; k < w; ++k) o[k] = static_cast<P>((q * above[k] + (256 - q) * bottom + 128) >> 8);
            else for (int k = 0; k < w; ++k) o[k] = static_cast<P>((wx[k] * l + (256 - wx[k]) * right + 128) >> 8);
        }
    }
    void Directional(int p, int x, int y, bool have_left, bool have_above, int mode, int w, int h, int maxx, int maxy, P* above, P* left, P* d, ptrdiff_t st) {
        const int angle = Mode_To_Angle[mode] + angle_[p > 0] * (interintra_ ? 0 : 3);
        int up_a = 0, up_l = 0;
        if (s_.intra_edge) {
            const bool smooth = angle != 90 && angle != 180 ? SmoothSides(p) : false;
            if (angle != 90 && angle != 180) {
                if (angle > 90 && angle < 180 && w + h >= 24) above[-1] = left[-1] = static_cast<P>((left[0] * 5 + above[-1] * 6 + above[0] * 5 + 8) >> 4);
                if (have_above) FilterEdge(above - 1, std::min(w, maxx - x + 1) + (angle < 90 ? h : 0) + 1, EdgeStrength(w + h, smooth, angle - 90));
                if (have_left) FilterEdge(left - 1, std::min(h, maxy - y + 1) + (angle > 180 ? w : 0) + 1, EdgeStrength(w + h, smooth, angle - 180));
            }
            const auto wanted = [&](int k) { k = std::abs(k); return k > 0 && k < 40 && w + h <= (smooth ? 8 : 16); };
            up_a = wanted(angle - 90);
            if (up_a) Upsample(above, w + (angle < 90 ? h : 0));
            up_l = wanted(angle - 180);
            if (up_l) Upsample(left, h + (angle > 180 ? w : 0));
        }
        if (angle == 90) { for (int i = 0; i < h; ++i) std::memcpy(d + i * st, above, static_cast<size_t>(w) * sizeof(P)); return; }
        if (angle == 180) { for (int i = 0; i < h; ++i) std::fill(d + i * st, d + i * st + w, left[i]); return; }
        if (angle < 90) {
            const int dx = Dr_Intra_Derivative[angle], last = (w + h - 1) << up_a;
            for (int i = 0; i < h; ++i) {
                P* const o = d + i * st;
                const int idx = (i + 1) * dx, sh = ((idx << up_a) >> 1) & 31;
                int base = idx >> (6 - up_a);
                for (int k = 0; k < w; ++k, base += 1 << up_a) o[k] = base < last ? static_cast<P>((above[base] * (32 - sh) + above[base + 1] * sh + 16) >> 5) : above[last];
            }
            return;
        }
        if (angle > 180) {
            const int dy = Dr_Intra_Derivative[270 - angle];
            for (int k = 0; k < w; ++k) {
                const int idx = (k + 1) * dy, sh = ((idx << up_l) >> 1) & 31;
                int base = idx >> (6 - up_l);
                for (int i = 0; i < h; ++i, base += 1 << up_l) d[i * st + k] = static_cast<P>((left[base] * (32 - sh) + left[base + 1] * sh + 16) >> 5);
            }
            return;
        }
        const int dx = Dr_Intra_Derivative[180 - angle], dy = Dr_Intra_Derivative[angle - 90];
        for (int i = 0; i < h; ++i) {
            P* const o = d + i * st;
            for (int k = 0; k < w; ++k) {
                int idx = (k << 6) - (i + 1) * dx, base = idx >> (6 - up_a);
                if (base >= -(1 << up_a)) { const int sh = ((idx << up_a) >> 1) & 31; o[k] = static_cast<P>((above[base] * (32 - sh) + above[base + 1] * sh + 16) >> 5); continue; }
                idx = (i << 6) - (k + 1) * dy;
                base = idx >> (6 - up_l);
                const int sh = ((idx << up_l) >> 1) & 31;
                o[k] = static_cast<P>((left[base] * (32 - sh) + left[base + 1] * sh + 16) >> 5);
            }
        }
    }
    void FromLuma(int p, int x, int y, int tx) { // 7.11.5
        const int w = Tx_Width[tx], h = Tx_Height[tx], sx = s_.sx, sy = s_.sy, alpha = cfl_[p - 1];
        i16 L[32 * 32];
        int sum = 0;
        const P* const luma = Cur(0, 0, 0);
        const ptrdiff_t st = Stride(0);
        for (int i = 0; i < h; ++i) {
            const int ly = std::min((y + i) << sy, luma_h_ - (1 << sy));
            for (int k = 0; k < w; ++k) {
                const int lx = std::min((x + k) << sx, luma_w_ - (1 << sx));
                int t = 0;
                for (int a = 0; a <= sy; ++a) for (int c = 0; c <= sx; ++c) t += luma[(ly + a) * st + lx + c];
                sum += L[i * 32 + k] = static_cast<i16>(t << (3 - sx - sy));
            }
        }
        const int n = Tx_Width_Log2[tx] + Tx_Height_Log2[tx], avg = (sum + (1 << n >> 1)) >> n;
        P* const d = Cur(p, x, y);
        const int dc = d[0];
        for (int i = 0; i < h; ++i)
            for (int k = 0; k < w; ++k) { const int v = alpha * (L[i * 32 + k] - avg), r = v >= 0 ? (v + 32) >> 6 : -((-v + 32) >> 6); d[i * Stride(p) + k] = static_cast<P>(Clip3(0, max_, dc + r)); }
    }

    // ---- what is left over (5.11.34 on) ----
    int TxOf(int p) const {
        if (!p) return b_->tx_size;
        const int t = Max_Tx_Size_Rect[SubSize(size_, s_.sx, s_.sy)];
        if (Tx_Width[t] == 64 || Tx_Height[t] == 64) return Tx_Width[t] == 16 ? TX_16X32 : Tx_Height[t] == 16 ? TX_32X16 : TX_32X32;
        return t;
    }
    void Residual() {
        const int wc = std::max(1, w4_ >> 4), hc = std::max(1, h4_ >> 4), chunk = wc > 1 || hc > 1 ? static_cast<int>(BLOCK_64X64) : size_;
        for (int cy = 0; cy < hc; ++cy)
            for (int cx = 0; cx < wc; ++cx)
                for (int p = 0; p < (chroma_ ? 3 : 1); ++p) {
                    const int sx = Sx(p), sy = Sy(p), size = SubSize(chunk, sx, sy);
                    if (b_->is_inter && !lossless_ && !p) { TransformTree((c_ + (cx << 4)) * 4, (r_ + (cy << 4)) * 4, W4(size) * 4, H4(size) * 4); continue; }
                    const int tx = lossless_ ? static_cast<int>(TX_4X4) : TxOf(p), dx = Tx_Width[tx] >> 2, dy = Tx_Height[tx] >> 2, bx = (c_ >> sx) * 4, by = (r_ >> sy) * 4;
                    for (int y = 0; y < H4(size); y += dy) for (int x = 0; x < W4(size); x += dx) TransformBlock(p, bx, by, tx, x + ((cx << 4) >> sx), y + ((cy << 4) >> sy));
                }
    }
    void TransformTree(int x, int y, int w, int h) {
        if (x >= h_.mi_cols * 4 || y >= h_.mi_rows * 4) return;
        const int t = j_.inter_tx[Place(y >> 2, x >> 2)];
        if (w <= Tx_Width[t] && h <= Tx_Height[t]) { TransformBlock(0, x, y, w == Tx_Width[t] && h == Tx_Height[t] ? t : FindTx(w, h), 0, 0); return; }
        if (w > h) { TransformTree(x, y, w / 2, h); TransformTree(x + w / 2, y, w / 2, h); }
        else if (w < h) { TransformTree(x, y, w, h / 2); TransformTree(x, y + h / 2, w, h / 2); }
        else { w /= 2; h /= 2; TransformTree(x, y, w, h); TransformTree(x + w, y, w, h); TransformTree(x, y + h, w, h); TransformTree(x + w, y + h, w, h); }
    }
    void TransformBlock(int p, int bx, int by, int tx, int x, int y) {
        const int px = bx + 4 * x, py = by + 4 * y, sx = Sx(p), sy = Sy(p), row = (py << sy) >> 2, col = (px << sx) >> 2, mask = s_.sb128 ? 31 : 15;
        const int br = (row & mask) >> sy, bc = (col & mask) >> sx, dx = Tx_Width[tx] >> 2, dy = Tx_Height[tx] >> 2, maxx = (h_.mi_cols * 4) >> sx, maxy = (h_.mi_rows * 4) >> sy;
        if (px >= maxx || py >= maxy) return;
        if (reading_) { if (!b_->skip) Coefficients(p, px, py, tx); return; }
        if (!b_->is_inter) {
            if (b_->pal[p > 0]) {
                const u16* const colors = p == 2 ? colors_v_ : b_->colors[p];
                const u8* const map = map_at_[p > 0] + (y * 4) * 64 + x * 4;
                P* const d = Cur(p, px, py);
                for (int i = 0; i < dy * 4; ++i) for (int k = 0; k < dx * 4; ++k) d[i * Stride(p) + k] = static_cast<P>(colors[map[i * 64 + k]]);
            } else {
                const bool cfl = p && b_->uv_mode == UV_CFL_PRED;
                PredictIntra(p, px, py, avail_l_[p > 0] || x > 0, avail_u_[p > 0] || y > 0, decoded_[p][br][bc + dx + 1], decoded_[p][br + dy + 1][bc], !p ? b_->y_mode : cfl ? static_cast<int>(DC_PRED) : b_->uv_mode,
                             Tx_Width_Log2[tx], Tx_Height_Log2[tx]);
                if (cfl) FromLuma(p, px, py, tx);
            }
            if (!p) { luma_w_ = px + dx * 4; luma_h_ = py + dy * 4; }
        }
        if (!b_->skip) Add(p, px, py, tx);
        const int gh = (h_.mi_rows + sy) >> sy, rows = std::min(dy, gh - (py >> 2)); // (to the right there is room: rows are padded to 32)
        Same(&j_.tx[p][static_cast<size_t>(py / 4) * static_cast<size_t>(j_.stride4) + static_cast<size_t>(px / 4)], j_.stride4, tx, dx, rows);
        Same(reinterpret_cast<u8*>(&decoded_[p][br + 1][bc + 1]), sizeof decoded_[p][0], 1, dx, dy);
    }
    int TxSet(int tx) const {
        const int sqr = Tx_Size_Sqr[tx], up = Tx_Size_Sqr_Up[tx];
        if (up > TX_32X32) return 0;
        if (b_->is_inter) return h_.reduced_tx || up == TX_32X32 ? 3 : sqr == TX_16X16 ? 2 : 1;
        return up == TX_32X32 ? 0 : h_.reduced_tx || sqr == TX_16X16 ? 2 : 1;
    }
    void SetTxType(int x4, int y4, int tx, int type) {
        Same(&j_.tx_types[Place(y4, x4)], j_.stride4, type, Tx_Width[tx] >> 2, std::min(Tx_Height[tx] >> 2, h_.mi_rows - y4));
    }
    int ReadTxType(int tx) {
        const int set = TxSet(tx), sqr = Tx_Size_Sqr[tx];
        if (!set || QIndex(b_->segment, true) <= 0) return DCT_DCT;
        if (b_->is_inter)
            return set == 1 ? Tx_Type_Inter_Inv_Set1[sym_.S(cdf_.inter_tx1[sqr])] : set == 2 ? Tx_Type_Inter_Inv_Set2[sym_.S(cdf_.inter_tx2)] : Tx_Type_Inter_Inv_Set3[sym_.S(cdf_.inter_tx3[sqr])];
        const int dir = use_filter_intra_ ? Filter_Intra_Mode_To_Intra_Dir[filter_mode_] : b_->y_mode;
        return set == 1 ? Tx_Type_Intra_Inv_Set1[sym_.S(cdf_.intra_tx1[sqr][dir])] : Tx_Type_Intra_Inv_Set2[sym_.S(cdf_.intra_tx2[sqr][dir])];
    }
    int TxType(int p, int tx, int x4, int y4) {
        if (lossless_ || Tx_Size_Sqr_Up[tx] > TX_32X32) return DCT_DCT;
        if (!p) return j_.tx_types[Place(y4, x4)];
        int t;
        if (b_->is_inter) t = j_.tx_types[Place(std::max(r_, y4 << s_.sy), std::max(c_, x4 << s_.sx))];
        else t = Mode_To_Txfm[b_->uv_mode];
        const int set = TxSet(tx);
        return (b_->is_inter ? Tx_Type_In_Set_Inter[set][t] : Tx_Type_In_Set_Intra[set][t]) ? t : static_cast<int>(DCT_DCT);
    }
    // ---- the levels and signs of a block's coefficients: most of the work of reading a film. In functions of their own, where the decoder's
    // state stays in registers, and once more for processors that have shifts by registers (BMI2) and forms with three operands (AVX2).
    struct Levels { u8* lv; const u32* at; u16 (*base)[5]; u16 (*br)[5]; u32* found; int eob; ptrdiff_t ls; };
    struct Signs { const u32* found; const u16* q; const u8* matrix; int denom, top; };
    static constexpr u8 kKept[16] = {0, 65, 130, 195, 196, 197, 198, 199, 200, 201, 202, 203, 204, 205, 206, 207};
    [[gnu::always_inline]] static int More(Symbols& sym, u16 (*br)[5], int level, int near, u32 place) { // past 2: steps of up to 3, four times at most
        u16* const cdf = br[std::min((near + 1) >> 1, 6) + 7 * static_cast<int>(place >> 27)];
        for (int i = 0; i < 4; ++i) { const int v = sym.Get4(cdf); level += v; if (v < 3) break; }
        return level;
    }
    template <int kind> [[gnu::always_inline]] static u32 RestOf(Symbols& state, const Levels& a, u32 many) {
        Symbols sym = state;
        u8* const lv = a.lv;
        const u32* const at = a.at;
        u16 (*const base)[5] = a.base;
        u16 (*const br)[5] = a.br;
        u32* const found = a.found;
        const ptrdiff_t ls = a.ls;
        for (int c = a.eob - 2; c >= 0; --c) {
            const u32 place = at[c];
            u8* const l = lv + (place >> 10 & 2047);
            const int near = l[1] + l[ls] + (kind == 0 ? l[ls + 1] : kind == 1 ? l[2] : l[2 * ls]);
            int k;
            if (kind == 0 && !c) k = 0;
            else {
                const int mag = (near >> 6) + (kind == 0 ? (l[2] >> 6) + (l[2 * ls] >> 6) : kind == 1 ? (l[3] >> 6) + (l[4] >> 6) : (l[3 * ls] >> 6) + (l[4 * ls] >> 6));
                k = std::min((mag + 1) >> 1, 4) + static_cast<int>(place >> 21 & 63);
            }
            int level = sym.Get4(base[k]);
            if (level > 2) level = More(sym, br, level, near & 63, place);
            *l = kKept[level];
            found[many] = (place & 1023) | static_cast<u32>(level) << 10 | static_cast<u32>(!c) << 31;
            many += level != 0;
        }
        state = sym;
        return many;
    }
    [[gnu::noinline]] u32 Golomb(Symbols& sym) {
        int n = 0;
        while (!sym.Bool()) if (++n == 32) Bad("a coefficient without an end");
        u32 v = 1;
        while (n--) v = v << 1 | static_cast<u32>(sym.Bool());
        return v + 14;
    }
    [[gnu::always_inline]] u32* SignsOf(Symbols& state, const Signs& a, u32 many, u32* next, int& sum, int& dc) {
        Symbols sym = state;
        const u32* const found = a.found;
        const u32 qac = a.q[1];
        u32 cul = static_cast<u32>(sum);
        while (many) {
            const u32 one_of = found[--many], pos = one_of & 1023;
            u32 level = one_of >> 10 & 63u;
            const int sign = static_cast<int>(sym.Even());
            if (level > 14) { state = sym; level = Golomb(state) & 0xFFFFF; sym = state; }
            if (!pos) dc = sign ? 1 : 2;
            cul = std::min<u32>(63, cul + level);
            u32 k = pos ? qac : a.q[0];
            if (a.matrix) k = (k * a.matrix[pos] + 16) >> 5;
            const int v = static_cast<int>((u64{level} * k & 0xFFFFFF) >> a.denom);
            *next++ = static_cast<u32>((std::min(v, a.top - 1 + sign) ^ -sign) + sign) << 10 | pos;
        }
        sum = static_cast<int>(cul);
        state = sym;
        return next;
    }
    template <int kind> [[gnu::noinline]] static u32 Rest(Symbols& s, const Levels& a, u32 many) { return RestOf<kind>(s, a, many); }
#if defined(NEXUS_AV1_SSE2) && (defined(__clang__) || defined(__GNUC__))
#define NEXUS_AV1_FAST [[gnu::target("avx2,bmi,bmi2,lzcnt"), gnu::noinline]]
#else
#define NEXUS_AV1_FAST [[gnu::noinline]]
#endif
    template <int kind> NEXUS_AV1_FAST static u32 RestFast(Symbols& s, const Levels& a, u32 many) { return RestOf<kind>(s, a, many); }
    NEXUS_AV1_FAST u32* SignsFast(Symbols& s, const Signs& a, u32 many, u32* next, int& sum, int& dc) { return SignsOf(s, a, many, next, sum, dc); }
#undef NEXUS_AV1_FAST

    void Coefficients(int p, int px, int py, int tx) {
        const int x4 = px >> 2, y4 = py >> 2, sx = Sx(p), sy = Sy(p), w4 = Tx_Width[tx] >> 2, h4 = Tx_Height[tx] >> 2;
        const int size_ctx = (Tx_Size_Sqr[tx] + Tx_Size_Sqr_Up[tx] + 1) >> 1, uv = p > 0;
        u8* const al = &above_level_[p][static_cast<size_t>(x4)];
        u8* const ad = &above_dc_[p][static_cast<size_t>(x4)];
        u8* const ll = left_level_[p] + (y4 & (31 >> sy));
        u8* const ld = left_dc_[p] + (y4 & (31 >> sy));
        const int an = std::min(w4, (h_.mi_cols >> sx) - x4), ln = std::min(h4, (h_.mi_rows >> sy) - y4);
        int ctx;
        {
            int top = 0, left = 0;
            const int size = SubSize(size_, sx, sy), bw = 4 * W4(size), bh = 4 * H4(size), w = w4 * 4, h = h4 * 4;
            if (!p) {
                for (int i = 0; i < an; ++i) top = std::max<int>(top, al[i]);
                for (int i = 0; i < ln; ++i) left = std::max<int>(left, ll[i]);
                if (bw == w && bh == h) ctx = 0;
                else if (!top && !left) ctx = 1;
                else if (!top || !left) ctx = 2 + (std::max(top, left) > 3);
                else if (std::max(top, left) <= 3) ctx = 4;
                else ctx = std::min(top, left) <= 3 ? 5 : 6;
            } else {
                for (int i = 0; i < an; ++i) top |= al[i] | ad[i];
                for (int i = 0; i < ln; ++i) left |= ll[i] | ld[i];
                ctx = 7 + (top != 0) + (left != 0) + (bw * bh > w * h ? 3 : 0);
            }
        }
        if (sym_.S(cdf_.txb_skip[size_ctx][ctx])) {
            if (!p) SetTxType(x4, y4, tx, DCT_DCT);
            Same(al, 0, w4); Same(ad, 0, w4); Same(ll, 0, h4); Same(ld, 0, h4);
            *tape_->Room(1) = 0;
            ++tape_->used;
            return;
        }
        if (!p) SetTxType(x4, y4, tx, ReadTxType(tx));
        const int type = TxType(p, tx, x4, y4);
        const int cls = type == V_DCT || type == V_ADST || type == V_FLIPADST ? 2 : type == H_DCT || type == H_ADST || type == H_FLIPADST ? 1 : 0; // 0: in both directions
        const int adj = Adjusted_Tx_Size[tx], bwl = Tx_Width_Log2[adj], width = 1 << bwl, height = Tx_Height[adj];
        const int multi = std::min<int>(Tx_Width_Log2[tx], 5) + std::min<int>(Tx_Height_Log2[tx], 5) - 4, one = cls != 0;
        int pt;
        switch (multi) {
        case 0: pt = sym_.S(cdf_.eob16[uv][one]); break;
        case 1: pt = sym_.S(cdf_.eob32[uv][one]); break;
        case 2: pt = sym_.S(cdf_.eob64[uv][one]); break;
        case 3: pt = sym_.S(cdf_.eob128[uv][one]); break;
        case 4: pt = sym_.S(cdf_.eob256[uv][one]); break;
        case 5: pt = sym_.S(cdf_.eob512[uv]); break;
        default: pt = sym_.S(cdf_.eob1024[uv]); break;
        }
        ++pt;
        int eob = pt < 2 ? pt : (1 << (pt - 2)) + 1;
        if (pt >= 3) {
            int sh = pt - 3;
            if (sym_.S(cdf_.eob_extra[size_ctx][uv][pt - 3])) eob += 1 << sh;
            while (sh--) if (sym_.Bool()) eob += 1 << sh;
        }
        // Levels, up to 15 each, with room for the neighbours that contexts look at: the level, and above it (in 64s) no more than 3 of it,
        // so that one sum of three neighbours serves both contexts.
        const int ls = width + 4;
        u8* const lv = levels_;
        const Places::One& places = Places::Of().of[tx][cls];
        std::memset(lv, 0, static_cast<size_t>(places.reach[static_cast<size_t>(eob - 1)]) + static_cast<size_t>((cls == 2 ? 4 : 2) * ls) + 5); // (as far as neighbours are looked at)
        const u32* const at = places.at.data();
        const int last_row = places.rows[static_cast<size_t>(eob - 1)], last_col = places.columns[static_cast<size_t>(eob - 1)];
        u32* const found = nonzero_; // those that are not 0, the last one first: what `at` says, and the level above it
        u32 many = 0;
        Symbols sym = sym_; // (in registers: what is written below could be its members, for all the compiler knows)
        {
            auto* const base = cdf_.base[size_ctx][uv];
            auto* const br = cdf_.br[std::min(size_ctx, 3)][uv];
            {
                const int c = eob - 1, k = !c ? 0 : c <= (height << bwl) / 8 ? 1 : c <= (height << bwl) / 4 ? 2 : 3;
                int level = sym.S(cdf_.base_eob[size_ctx][uv][k]) + 1;
                if (level > 2) level = More(sym, br, level, 0, at[c]); // (nothing is around the last one)
                lv[at[c] >> 10 & 2047] = kKept[level];
                found[many++] = (at[c] & 1023) | static_cast<u32>(level) << 10 | static_cast<u32>(!c) << 31;
            }
            const Levels a{lv, at, base, br, found, eob, ls};
            const bool fast = fast_;
            if (cls == 0) many = fast ? RestFast<0>(sym, a, many) : Rest<0>(sym, a, many);
            else if (cls == 1) many = fast ? RestFast<1>(sym, a, many) : Rest<1>(sym, a, many);
            else many = fast ? RestFast<2>(sym, a, many) : Rest<2>(sym, a, many);
        }
        int cul = 0, dc_cat = 0;
        const u16* const q = quant_[b_->segment][p];
        const int qm = h_.qmatrix && !lossless_ && type < IDTX ? h_.qm[p] : 15;
        const u8* const matrix = qm < 15 ? Quantizer_Matrix[qm][uv] + Qm_Offset[tx] : nullptr;
        const int denom = tx == TX_64X64 || tx == TX_32X64 || tx == TX_64X32 ? 2 : tx == TX_32X32 || tx == TX_16X32 || tx == TX_32X16 || tx == TX_16X64 || tx == TX_64X16 ? 1 : 0;
        const int top = 1 << (7 + s_.bit_depth);
        u32* const word = tape_->Room(static_cast<size_t>(eob) + 1);
        u32* next = word + 1;
        if (many && found[many - 1] >> 31) { // the first of all: its sign goes by the neighbours'
            const u32 one_of = found[--many], pos = one_of & 1023;
            int near = 0;
            for (int i = 0; i < an; ++i) near += ad[i] == 1 ? -1 : ad[i] == 2;
            for (int i = 0; i < ln; ++i) near += ld[i] == 1 ? -1 : ld[i] == 2;
            const int sign = sym.S(cdf_.dc_sign[uv][near < 0 ? 1 : near > 0 ? 2 : 0]);
            u32 level = one_of >> 10 & 63u;
            if (level > 14) level = Golomb(sym);
            if (!pos) dc_cat = sign ? 1 : 2;
            level &= 0xFFFFF;
            cul = static_cast<int>(std::min<u32>(63, level));
            const int v = static_cast<int>((u64{level} * (matrix ? (q[pos != 0] * matrix[pos] + 16u) >> 5 : q[pos != 0]) & 0xFFFFFF) >> denom);
            *next++ = static_cast<u32>((std::min(v, top - 1 + sign) ^ -sign) + sign) << 10 | pos;
        }
        const Signs a{found, q, matrix, denom, top};
        next = fast_ ? SignsFast(sym, a, many, next, cul, dc_cat) : SignsOf(sym, a, many, next, cul, dc_cat);
        sym_ = sym;
        Same(al, cul, w4); Same(ad, dc_cat, w4); Same(ll, cul, h4); Same(ld, dc_cat, h4);
        *word = static_cast<u32>(next - word - 1) | static_cast<u32>(type) << 11 | static_cast<u32>(last_row + 1) << 15 | static_cast<u32>(last_col + 1) << 21 | (eob == 1 && type == DCT_DCT ? kDcOnly : 0);
        tape_->used += static_cast<size_t>(next - word);
    }
    // The inverse transform of what the tape has next.
    void Add(int p, int px, int py, int tx) {
        const u32* q = tape_->data.get() + tape_->at;
        const u32 word = *q++, n = word & 2047;
        tape_->at += 1 + n;
        if (!word) return;
        for (u32 i = 0; i < n; ++i) coef_[q[i] & 1023] = static_cast<i32>(q[i]) >> 10;
        const int type = word >> 11 & 15, rows = word >> 15 & 63, columns = word >> 21 & 63;
        P* const d = Cur(p, px, py);
        if (lossless_) d_.hadamard(coef_, d, Stride(p), s_.bit_depth);
        else d_.transform(coef_, Tx_Width_Log2[tx], Tx_Height_Log2[tx], kColumnKind[type], kRowKind[type], Transform_Row_Shift[tx], rows, columns, word & kDcOnly, d, Stride(p), s_.bit_depth);
    }

    // ---- state ----
    static constexpr int kRoom = 288;
    Job& j_;
    const int number_;
    const Sequence& s_;
    const Header& h_;
    const Dsp& d_;
    std::deque<Block>& arena_;
    const int max_, planes_, row0_, row1_, col0_, col1_;
    Symbols sym_;
    Cdfs cdf_;
    std::vector<u8> above_level_[3], above_dc_[3], above_seg_;
    u8 left_level_[3][64] = {}, left_dc_[3][64] = {}, left_seg_[64] = {};
    bool decoded_[3][36][36];
    Lr ref_lr_[3];
    bool read_deltas_ = false;
    int q_index_ = 0;
    i8 delta_lf_[4] = {};
    u16 quant_[8][3][2] = {};
    // the block at hand
    Block* b_ = nullptr;
    Block* above_ = nullptr;
    Block* left_ = nullptr;
    int r_ = 0, c_ = 0, size_ = 0, w4_ = 0, h4_ = 0;
    bool chroma_ = false, avail_u_[2] = {}, avail_l_[2] = {}, lossless_ = false;
    bool interintra_ = false, wedge_interintra_ = false, use_filter_intra_ = false, local_ok_ = false, match_ = false;
    int interintra_mode_ = 0, wedge_index_ = 0, wedge_sign_ = 0, mask_type_ = 0, compound_type_ = 0, filter_mode_ = 0, angle_[2] = {}, cfl_[2] = {}, luma_w_ = 0, luma_h_ = 0;
    int left_ref_[2] = {}, above_ref_[2] = {};
    bool left_intra_ = false, above_intra_ = false, left_single_ = false, above_single_ = false;
    Mv stack_[10][2], global_[2];
    int weight_[10] = {}, drl_[10] = {}, found_ = 0, new_count_ = 0, new_ctx_ = 0, ref_ctx_ = 0, zero_ctx_ = 0, mv_idx_ = 0, samples_ = 0, scanned_ = 0, sample_[8][4] = {};
    i32 local_[6] = {};
    u16 colors_v_[8] = {};
    u8 map_[2][64 * 64];
    u32 map_from_[2] = {};
    const u8* map_at_[2] = {};
    Tape* tape_ = nullptr;
    bool reading_ = true; // or putting together
    u8 levels_[36 * 36 + 64];
    u32 nonzero_[1024];
    const bool fast_ = HostHasAvx2Fma() && HostHasBmi();
    alignas(16) i32 coef_[32 * 32] = {};
    alignas(16) i16 pred_[3][kPredStride * 128];
    i16 scaled_[128 * (2 * 128 + 16)];
    u8 mask_[kPredStride * 128];
    P blend_[kPredStride * 128];
    P room_[kRoom * (2 * 128 + 16)];
};
