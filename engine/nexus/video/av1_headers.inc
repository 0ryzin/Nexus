// SPDX-License-Identifier: GPL-3.0-or-later
// The headers of AV1, the pictures kept, and what drives it all. Included by av1.cpp. Original NEXUS code.

struct Av1Decoder::Impl {
    explicit Impl(int helpers) : pool(Helpers(helpers)), builders(Helpers(helpers)) {}
    static int Helpers(int n) { return n >= 0 ? n : std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 1, 6); }
    ~Impl() { Drop(); Settle(); }
    Pool pool, builders; // for the filters, which wait for what the others put together: apart, so that they cannot take all threads
    bool have_seq = false, grain_on = true;
    Sequence seq;
    std::array<FramePtr, 8> slots;
    JobPtr job;       // the picture whose tiles are being read
    int tiles_done = 0;
    int temporal = 0, spatial = 0, op_idc = 0;
    // the filters of the pictures before that are on their way
    std::mutex m;
    std::condition_variable cv;
    int running = 0;
    std::vector<JobPtr> spare; // their memory is used again
    std::vector<FramePtr> frames;
    struct Shown { FramePtr f; Grain grain; u64 tag; };
    std::deque<Shown> pending; // decoded, not given out: with `ahead` the newest stays until the next call, while its filters run
    bool ahead = false;
    u64 tag = 0;
    Shown shown{};             // the last of them
    bool hurry = false, left_out = false; // `left_out`: the tiles that come are of a picture that is not decoded
    u64 left_out_so_far = 0;

    void Settle(int left = 0) { std::unique_lock<std::mutex> g(m); cv.wait(g, [&] { return running <= left; }); }
    void Drop() { if (job && job->started) { job->Stop(); Settle(); } job.reset(); } // a picture that is not finished
    void Reset() { Drop(); Settle(); pending.clear(); shown = {}; left_out = false; for (auto& s : slots) s.reset(); have_seq = false; }

    // ---- 5.5 ----
    void ReadSequence(Bits& b) {
        Sequence s;
        s.profile = static_cast<int>(b.F(3));
        if (s.profile > 2) Bad("an AV1 profile that does not exist");
        b.F(1);
        s.reduced = b.B();
        if (s.reduced) b.F(5);
        else {
            if (b.B()) { // timing
                b.F(32); b.F(32);
                s.equal_interval = b.B();
                if (s.equal_interval) b.Uvlc();
                s.decoder_model = b.B();
                if (s.decoder_model) { s.delay_bits = static_cast<int>(b.F(5)) + 1; b.F(32); s.removal_bits = static_cast<int>(b.F(5)) + 1; s.present_bits = static_cast<int>(b.F(5)) + 1; }
            }
            const bool delay = b.B();
            s.points = static_cast<int>(b.F(5)) + 1;
            for (int i = 0; i < s.points; ++i) {
                s.idc[i] = static_cast<int>(b.F(12));
                if (b.F(5) > 7) b.F(1);
                if (s.decoder_model && (s.model_op[i] = b.B())) { b.F(s.delay_bits); b.F(s.delay_bits); b.F(1); }
                if (delay && b.B()) b.F(4);
            }
        }
        op_idc = s.idc[0];
        s.w_bits = static_cast<int>(b.F(4)) + 1;
        s.h_bits = static_cast<int>(b.F(4)) + 1;
        s.max_w = static_cast<int>(b.F(s.w_bits)) + 1;
        s.max_h = static_cast<int>(b.F(s.h_bits)) + 1;
        s.ids = !s.reduced && b.B();
        if (s.ids) { s.id_delta_bits = static_cast<int>(b.F(4)) + 2; s.id_bits = static_cast<int>(b.F(3)) + s.id_delta_bits + 1; }
        s.sb128 = b.B();
        s.filter_intra = b.B();
        s.intra_edge = b.B();
        if (!s.reduced) {
            s.interintra = b.B(); s.masked = b.B(); s.warped = b.B(); s.dual_filter = b.B(); s.order_hint = b.B();
            if (s.order_hint) { s.jnt = b.B(); s.ref_mvs = b.B(); }
            s.force_screen = b.B() ? 2 : static_cast<int>(b.F(1));
            s.force_integer = s.force_screen > 0 ? (b.B() ? 2 : static_cast<int>(b.F(1))) : 2;
            if (s.order_hint) s.order_bits = static_cast<int>(b.F(3)) + 1;
        }
        s.superres = b.B(); s.cdef = b.B(); s.restoration = b.B();
        const bool high = b.B();
        s.bit_depth = s.profile == 2 && high ? (b.B() ? 12 : 10) : high ? 10 : 8;
        s.mono = s.profile != 1 && b.B();
        if (b.B()) { s.primaries = static_cast<int>(b.F(8)); s.transfer = static_cast<int>(b.F(8)); s.matrix = static_cast<int>(b.F(8)); }
        if (s.mono) s.full_range = b.B();
        else if (s.primaries == 1 && s.transfer == 13 && s.matrix == 0) { s.full_range = true; s.sx = s.sy = 0; }
        else {
            s.full_range = b.B();
            if (s.profile == 1) s.sx = s.sy = 0;
            else if (s.profile == 2) {
                if (s.bit_depth == 12) { s.sx = b.B(); s.sy = s.sx && b.B(); }
                else s.sy = 0;
            }
            if (s.sx && s.sy) b.F(2);
        }
        if (!s.mono) s.separate_uv = b.B();
        s.grain = b.B();
        if (b.Past()) Bad("the sequence header is cut off");
        seq = s;
        have_seq = true;
    }

    // ---- 5.9 ----
    static void ImageSize(Header& h) { h.mi_cols = 2 * ((h.w + 7) >> 3); h.mi_rows = 2 * ((h.h + 7) >> 3); }
    void Superres(Bits& b, Header& h) {
        h.superres = seq.superres && b.B();
        h.denom = h.superres ? static_cast<int>(b.F(3)) + 9 : 8;
        h.up_w = h.w;
        h.w = (h.up_w * 8 + h.denom / 2) / h.denom;
        ImageSize(h);
    }
    void FrameSize(Bits& b, Header& h, bool override_size) {
        h.w = override_size ? static_cast<int>(b.F(seq.w_bits)) + 1 : seq.max_w;
        h.h = override_size ? static_cast<int>(b.F(seq.h_bits)) + 1 : seq.max_h;
        Superres(b, h);
    }
    static void RenderSize(Bits& b, Header& h) {
        if (b.B()) { h.render_w = static_cast<int>(b.F(16)) + 1; h.render_h = static_cast<int>(b.F(16)) + 1; }
        else { h.render_w = h.up_w; h.render_h = h.h; }
    }
    void ShortRefs(Header& h, int last, int gold) { // 7.8
        const int cur = 1 << (seq.order_bits - 1);
        int hint[8];
        bool used[8] = {};
        for (int i = 0; i < 8; ++i) hint[i] = cur + Dist(seq, slots[static_cast<size_t>(i)] ? slots[static_cast<size_t>(i)]->order : 0, h.order);
        for (int& r : h.ref_idx) r = -1;
        h.ref_idx[0] = last; h.ref_idx[3] = gold;
        used[last] = used[gold] = true;
        const auto find = [&](bool backward, bool latest) {
            int r = -1;
            for (int i = 0; i < 8; ++i)
                if (!used[i] && (hint[i] >= cur) == backward && (r < 0 || (latest ? hint[i] >= hint[r] : hint[i] < hint[r]))) r = i;
            return r;
        };
        const auto put = [&](int ref, int i) { if (i >= 0) { h.ref_idx[ref - 1] = i; used[i] = true; } };
        put(ALTREF_FRAME, find(true, true));
        put(BWDREF_FRAME, find(true, false));
        put(ALTREF2_FRAME, find(true, false));
        for (int ref : {LAST2_FRAME, LAST3_FRAME, BWDREF_FRAME, ALTREF2_FRAME, ALTREF_FRAME}) if (h.ref_idx[ref - 1] < 0) put(ref, find(false, true));
        int r = 0;
        for (int i = 1; i < 8; ++i) if (hint[i] < hint[r]) r = i;
        for (int& v : h.ref_idx) if (v < 0) v = r;
    }
    static int TileLog2(int size, int target) { int k = 0; while ((size << k) < target) ++k; return k; }
    void Tiles(Bits& b, Header& h) {
        const int shift = seq.sb128 ? 5 : 4, cols = (h.mi_cols + (1 << shift) - 1) >> shift, rows = (h.mi_rows + (1 << shift) - 1) >> shift, size = shift + 2;
        const int max_w = 4096 >> size;
        int max_area = 4096 * 2304 >> (2 * size);
        const int min_cols = TileLog2(max_w, cols), max_cols = TileLog2(1, std::min(cols, 64)), max_rows = TileLog2(1, std::min(rows, 64)), min_all = std::max(min_cols, TileLog2(max_area, rows * cols));
        int i = 0;
        if (b.B()) {
            h.tile_cols_log2 = min_cols;
            while (h.tile_cols_log2 < max_cols && b.B()) ++h.tile_cols_log2;
            const int tw = (cols + (1 << h.tile_cols_log2) - 1) >> h.tile_cols_log2;
            for (int s = 0; s < cols; s += tw) h.col_starts[i++] = s << shift;
            h.tile_cols = i;
            h.tile_rows_log2 = std::max(min_all - h.tile_cols_log2, 0);
            while (h.tile_rows_log2 < max_rows && b.B()) ++h.tile_rows_log2;
            const int th = (rows + (1 << h.tile_rows_log2) - 1) >> h.tile_rows_log2;
            i = 0;
            for (int s = 0; s < rows; s += th) h.row_starts[i++] = s << shift;
            h.tile_rows = i;
        } else {
            int widest = 0;
            for (int s = 0; s < cols;) {
                if (i >= 64) Bad("too many tiles");
                h.col_starts[i++] = s << shift;
                const int n = static_cast<int>(b.Ns(static_cast<u32>(std::min(cols - s, max_w)))) + 1;
                widest = std::max(widest, n);
                s += n;
            }
            h.tile_cols = i;
            h.tile_cols_log2 = TileLog2(1, i);
            max_area = min_all > 0 ? (rows * cols) >> (min_all + 1) : rows * cols;
            const int max_h = std::max(max_area / widest, 1);
            i = 0;
            for (int s = 0; s < rows;) {
                if (i >= 64) Bad("too many tiles");
                h.row_starts[i++] = s << shift;
                s += static_cast<int>(b.Ns(static_cast<u32>(std::min(rows - s, max_h)))) + 1;
            }
            h.tile_rows = i;
            h.tile_rows_log2 = TileLog2(1, i);
        }
        h.col_starts[h.tile_cols] = h.mi_cols;
        h.row_starts[h.tile_rows] = h.mi_rows;
        if (h.tile_cols_log2 || h.tile_rows_log2) {
            h.update_tile = static_cast<int>(b.F(h.tile_cols_log2 + h.tile_rows_log2));
            h.tile_size_bytes = static_cast<int>(b.F(2)) + 1;
            if (h.update_tile >= h.tile_cols * h.tile_rows) Bad("a tile that does not exist");
        }
    }
    static int Subexp(Bits& b, int n) {
        for (int i = 0, mk = 0, k = 3;; ++i) {
            const int b2 = i ? k + i - 1 : k, a = 1 << b2;
            if (n <= mk + 3 * a) return static_cast<int>(b.Ns(static_cast<u32>(n - mk))) + mk;
            if (!b.B()) return static_cast<int>(b.F(b2)) + mk;
            mk += a;
        }
    }
    static void GlobalParam(Bits& b, Header& h, const i32* prev, int type, int ref, int i) {
        int abs_bits = 12, prec = 15;
        if (i < 2) { if (type == TRANSLATION) { abs_bits = 9 - !h.high_precision; prec = 3 - !h.high_precision; } else prec = 6; }
        const int diff = 16 - prec, round = i % 3 == 2 ? 65536 : 0, sub = i % 3 == 2 ? 1 << prec : 0, mx = 1 << abs_bits;
        const int r = (prev[i] >> diff) - sub + mx, n = 2 * mx + 1, v = Subexp(b, n);
        const auto recenter = [](int c, int q) { return q > 2 * c ? q : q & 1 ? c - ((q + 1) >> 1) : c + (q >> 1); };
        const int x = ((r << 1) <= n ? recenter(r, v) : n - 1 - recenter(n - 1 - r, v)) - mx;
        h.gm[ref][i] = x * (1 << diff) + round;
    }
    void ReadGrain(Bits& b, Header& h) {
        Grain& g = h.grain;
        g = Grain{};
        if (!seq.grain || (!h.show && !h.showable) || !b.B()) return;
        const int seed = static_cast<int>(b.F(16));
        if (h.type == INTER_FRAME && !b.B()) {
            const auto& f = slots[b.F(3)];
            if (!f) Bad("film grain of a picture that is not there");
            g = f->grain;
            g.seed = seed;
            g.apply = true;
            return;
        }
        g.apply = true;
        g.seed = seed;
        g.ny = static_cast<int>(b.F(4));
        if (g.ny > 14) Bad("film grain");
        for (int i = 0; i < g.ny; ++i) { g.y[i][0] = static_cast<u8>(b.F(8)); g.y[i][1] = static_cast<u8>(b.F(8)); }
        g.from_luma = !seq.mono && b.B();
        if (!(seq.mono || g.from_luma || (seq.sx && seq.sy && !g.ny))) {
            g.ncb = static_cast<int>(b.F(4));
            if (g.ncb > 10) Bad("film grain");
            for (int i = 0; i < g.ncb; ++i) { g.cb[i][0] = static_cast<u8>(b.F(8)); g.cb[i][1] = static_cast<u8>(b.F(8)); }
            g.ncr = static_cast<int>(b.F(4));
            if (g.ncr > 10) Bad("film grain");
            for (int i = 0; i < g.ncr; ++i) { g.cr[i][0] = static_cast<u8>(b.F(8)); g.cr[i][1] = static_cast<u8>(b.F(8)); }
        }
        g.scaling = static_cast<int>(b.F(2)) + 8;
        g.lag = static_cast<int>(b.F(2));
        const int luma = 2 * g.lag * (g.lag + 1), chroma = luma + (g.ny > 0);
        const auto coefficients = [&](i16* a, int n) { for (int i = 0; i < n; ++i) a[i] = static_cast<i16>(static_cast<int>(b.F(8)) - 128); };
        if (g.ny) coefficients(g.ay, luma);
        if (g.from_luma || g.ncb) coefficients(g.acb, chroma);
        if (g.from_luma || g.ncr) coefficients(g.acr, chroma);
        g.ar_shift = static_cast<int>(b.F(2)) + 6;
        g.scale_shift = static_cast<int>(b.F(2));
        if (g.ncb) { g.cb_mult = static_cast<int>(b.F(8)); g.cb_luma = static_cast<int>(b.F(8)); g.cb_off = static_cast<int>(b.F(9)); }
        if (g.ncr) { g.cr_mult = static_cast<int>(b.F(8)); g.cr_luma = static_cast<int>(b.F(8)); g.cr_off = static_cast<int>(b.F(9)); }
        g.overlap = b.B();
        g.restrict_range = b.B();
    }

    JobPtr ReadHeader(Bits& b) {
        JobPtr jp = NewJob();
        Header& h = jp->h;
        const Sequence& s = seq;
        jp->s = s;
        if (!s.reduced) {
            h.show_existing = b.B();
            if (h.show_existing) {
                h.existing = static_cast<int>(b.F(3));
                if (s.decoder_model && !s.equal_interval) b.F(s.present_bits);
                if (s.ids) b.F(s.id_bits);
                return jp;
            }
            h.type = static_cast<int>(b.F(2));
            h.intra = h.type == KEY_FRAME || h.type == INTRA_ONLY_FRAME;
            h.show = b.B();
            if (h.show && s.decoder_model && !s.equal_interval) b.F(s.present_bits);
            h.showable = h.show ? h.type != KEY_FRAME : b.B();
            h.resilient = h.type == SWITCH_FRAME || (h.type == KEY_FRAME && h.show) || b.B();
        } else h.resilient = true;
        const bool fresh = h.type == KEY_FRAME && h.show;
        if (fresh) for (auto& f : slots) f.reset();
        h.no_cdf_update = b.B();
        h.screen = s.force_screen == 2 ? b.B() : s.force_screen;
        h.integer_mv = h.screen && (s.force_integer == 2 ? b.B() : s.force_integer);
        if (h.intra) h.integer_mv = true;
        if (s.ids) h.id = static_cast<int>(b.F(s.id_bits));
        const bool override_size = h.type == SWITCH_FRAME || (!s.reduced && b.B());
        h.order = static_cast<int>(b.F(s.order_bits));
        h.primary = h.intra || h.resilient ? 7 : static_cast<int>(b.F(3));
        if (s.decoder_model && b.B())
            for (int i = 0; i < s.points; ++i)
                if (s.model_op[i] && (!s.idc[i] || ((s.idc[i] >> temporal & 1) && (s.idc[i] >> (spatial + 8) & 1)))) b.F(s.removal_bits);
        h.refresh = h.type == SWITCH_FRAME || fresh ? 0xFF : static_cast<int>(b.F(8));
        if ((!h.intra || h.refresh != 0xFF) && h.resilient && s.order_hint)
            for (auto& f : slots) { const int o = static_cast<int>(b.F(s.order_bits)); if (f && f->order != o) f.reset(); }
        if (h.intra) {
            FrameSize(b, h, override_size);
            RenderSize(b, h);
            if (h.screen && h.up_w == h.w) h.intrabc = b.B();
        } else {
            const bool brief = s.order_hint && b.B();
            if (brief) { const int last = static_cast<int>(b.F(3)), gold = static_cast<int>(b.F(3)); ShortRefs(h, last, gold); }
            for (int& r : h.ref_idx) { if (!brief) r = static_cast<int>(b.F(3)); if (s.ids) b.F(s.id_delta_bits); }
            bool found = false;
            if (override_size && !h.resilient)
                for (int r : h.ref_idx) {
                    if (!b.B()) continue;
                    const auto& f = slots[static_cast<size_t>(r)];
                    if (!f) Bad("a picture that refers to one that is not there");
                    h.w = f->up_w; h.h = f->h; h.render_w = f->render_w; h.render_h = f->render_h;
                    Superres(b, h);
                    found = true;
                    break;
                }
            if (!found) { FrameSize(b, h, override_size); RenderSize(b, h); }
            h.high_precision = !h.integer_mv && b.B();
            h.interp = b.B() ? 4 : static_cast<int>(b.F(2));
            h.switchable_motion = b.B();
            h.use_ref_mvs = !h.resilient && s.ref_mvs && b.B();
            for (int i = 0; i < 7; ++i) {
                const auto& f = slots[static_cast<size_t>(h.ref_idx[i])];
                if (!f) Bad("a picture that refers to one that is not there");
                if (f->bits != s.bit_depth || f->sx != s.sx || f->sy != s.sy || f->planes != (s.mono ? 1 : 3)) Bad("a picture that refers to one of another kind");
                if (2 * h.w < f->up_w || 2 * h.h < f->h || h.w > 16 * f->up_w || h.h > 16 * f->h) Bad("a picture that refers to one of too different a size");
                jp->refs[static_cast<size_t>(i)] = f;
                h.order_hints[i + 1] = f->order;
                h.sign_bias[i + 1] = Dist(s, f->order, h.order) > 0;
            }
        }
        if (h.w < 1 || h.h < 1 || h.w > 16384 || h.h > 16384) Bad("the picture's size");
        h.no_end_update = s.reduced || h.no_cdf_update || b.B();
        const Frame* prev = h.primary == 7 ? nullptr : slots[static_cast<size_t>(h.ref_idx[h.primary])].get();
        jp->cdfs = std::make_shared<Cdfs>();
        i32 prev_gm[8][6];
        for (auto& g : prev_gm) for (int i = 0; i < 6; ++i) g[i] = i % 3 == 2 ? 65536 : 0;
        if (!prev) jp->cdfs->InitModes();
        else {
            std::memcpy(jp->cdfs.get(), prev->cdfs.get(), sizeof(Cdfs));
            std::memcpy(prev_gm, prev->gm, sizeof prev_gm);
            h.deltas = prev->deltas;
            h.seg = prev->seg;
        }
        Tiles(b, h);
        // the quantizers
        h.base_q = static_cast<int>(b.F(8));
        const auto delta = [&] { return b.B() ? b.Su(7) : 0; };
        h.dc_y = delta();
        if (!s.mono) {
            const bool apart = s.separate_uv && b.B();
            h.dc_u = delta(); h.ac_u = delta();
            if (apart) { h.dc_v = delta(); h.ac_v = delta(); } else { h.dc_v = h.dc_u; h.ac_v = h.ac_u; }
        }
        h.qmatrix = b.B();
        if (h.qmatrix) { h.qm[0] = static_cast<int>(b.F(4)); h.qm[1] = static_cast<int>(b.F(4)); h.qm[2] = s.separate_uv ? static_cast<int>(b.F(4)) : h.qm[1]; }
        // segments
        h.seg_enabled = b.B();
        if (h.seg_enabled) {
            bool data = true;
            h.seg_update_map = true;
            if (prev) { h.seg_update_map = b.B(); h.seg_temporal = h.seg_update_map && b.B(); data = b.B(); }
            if (data)
                for (int i = 0; i < 8; ++i)
                    for (int k = 0; k < 8; ++k) {
                        int v = 0;
                        h.seg.on[i][k] = b.B();
                        if (h.seg.on[i][k]) {
                            const int bits = Segmentation_Feature_Bits[k], limit = Segmentation_Feature_Max[k];
                            v = Segmentation_Feature_Signed[k] ? Clip3(-limit, limit, b.Su(1 + bits)) : Clip3(0, limit, static_cast<int>(b.F(bits)));
                        }
                        h.seg.data[i][k] = static_cast<i16>(v);
                    }
        } else h.seg = Segments{};
        for (int i = 0; i < 8; ++i) for (int k = 0; k < 8; ++k) if (h.seg.on[i][k]) { h.seg_last = i; h.seg_pre_skip |= k >= SEG_REF_FRAME; }
        if (h.base_q) h.delta_q = b.B();
        if (h.delta_q) {
            h.delta_q_res = static_cast<int>(b.F(2));
            if (!h.intrabc) h.delta_lf = b.B();
            if (h.delta_lf) { h.delta_lf_res = static_cast<int>(b.F(2)); h.delta_lf_multi = b.B(); }
        }
        if (!prev) jp->cdfs->InitCoefficients(h.base_q);
        h.coded_lossless = true;
        for (int i = 0; i < 8; ++i) {
            const int q = h.seg_enabled && h.seg.on[i][SEG_ALT_Q] ? Clip3(0, 255, h.base_q + h.seg.data[i][SEG_ALT_Q]) : h.base_q;
            h.lossless[i] = !q && !h.dc_y && !h.ac_u && !h.dc_u && !h.ac_v && !h.dc_v;
            h.coded_lossless &= h.lossless[i];
        }
        h.all_lossless = h.coded_lossless && h.w == h.up_w;
        // the filters
        if (h.coded_lossless || h.intrabc) h.deltas = LoopDeltas{};
        else {
            h.lf_level[0] = static_cast<int>(b.F(6)); h.lf_level[1] = static_cast<int>(b.F(6));
            if (!s.mono && (h.lf_level[0] || h.lf_level[1])) { h.lf_level[2] = static_cast<int>(b.F(6)); h.lf_level[3] = static_cast<int>(b.F(6)); }
            h.sharpness = static_cast<int>(b.F(3));
            h.lf_deltas = b.B();
            if (h.lf_deltas && b.B()) {
                for (i8& d : h.deltas.ref) if (b.B()) d = static_cast<i8>(b.Su(7));
                for (i8& d : h.deltas.mode) if (b.B()) d = static_cast<i8>(b.Su(7));
            }
        }
        if (!h.coded_lossless && !h.intrabc && s.cdef) {
            h.cdef_damping = static_cast<int>(b.F(2)) + 3;
            h.cdef_bits = static_cast<int>(b.F(2));
            for (int i = 0; i < 1 << h.cdef_bits; ++i)
                for (auto* c : {&h.cdef_y[i], &h.cdef_uv[i]}) {
                    if (s.mono && c == &h.cdef_uv[i]) break;
                    (*c)[0] = static_cast<int>(b.F(4));
                    (*c)[1] = static_cast<int>(b.F(2));
                    (*c)[1] += (*c)[1] == 3;
                }
        }
        if (!h.all_lossless && !h.intrabc && s.restoration) {
            static constexpr int kTypes[4] = {0, 3, 1, 2};
            bool any = false, chroma = false;
            for (int p = 0; p < (s.mono ? 1 : 3); ++p) { h.lr_type[p] = kTypes[b.F(2)]; if (h.lr_type[p]) { any = true; chroma |= p > 0; } }
            if (any) {
                int shift = b.B();
                if (s.sb128) ++shift; else if (shift) shift += b.B();
                h.lr_size[0] = 64 << shift;
                h.lr_size[1] = h.lr_size[2] = h.lr_size[0] >> (s.sx && s.sy && chroma ? static_cast<int>(b.B()) : 0);
            }
        }
        h.tx_mode = h.coded_lossless ? 0 : b.B() ? 2 : 1;
        h.reference_select = !h.intra && b.B();
        if (!h.intra && h.reference_select && s.order_hint) { // 5.9.22
            int fwd = -1, back = -1, second = -1;
            const auto hint = [&](int i) { return h.order_hints[i + 1]; };
            for (int i = 0; i < 7; ++i) {
                const int d = Dist(s, hint(i), h.order);
                if (d < 0) { if (fwd < 0 || Dist(s, hint(i), hint(fwd)) > 0) fwd = i; }
                else if (d > 0 && (back < 0 || Dist(s, hint(i), hint(back)) < 0)) back = i;
            }
            if (fwd >= 0 && back < 0)
                for (int i = 0; i < 7; ++i) if (Dist(s, hint(i), hint(fwd)) < 0 && (second < 0 || Dist(s, hint(i), hint(second)) > 0)) second = i;
            const int other = back >= 0 ? back : second;
            if (fwd >= 0 && other >= 0) { h.skip_refs[0] = 1 + std::min(fwd, other); h.skip_refs[1] = 1 + std::max(fwd, other); h.skip_mode = b.B(); }
        }
        h.warped = !h.intra && !h.resilient && s.warped && b.B();
        h.reduced_tx = b.B();
        for (auto& g : h.gm) for (int i = 0; i < 6; ++i) g[i] = i % 3 == 2 ? 65536 : 0;
        if (!h.intra)
            for (int ref = 1; ref < 8; ++ref) {
                const int type = b.B() ? (b.B() ? ROTZOOM : b.B() ? TRANSLATION : AFFINE) : IDENTITY;
                h.gm_type[ref] = type;
                if (type >= ROTZOOM) {
                    GlobalParam(b, h, prev_gm[ref], type, ref, 2);
                    GlobalParam(b, h, prev_gm[ref], type, ref, 3);
                    if (type == AFFINE) { GlobalParam(b, h, prev_gm[ref], type, ref, 4); GlobalParam(b, h, prev_gm[ref], type, ref, 5); }
                    else { h.gm[ref][4] = -h.gm[ref][3]; h.gm[ref][5] = h.gm[ref][2]; }
                }
                if (type >= TRANSLATION) { GlobalParam(b, h, prev_gm[ref], type, ref, 0); GlobalParam(b, h, prev_gm[ref], type, ref, 1); }
            }
        ReadGrain(b, h);
        if (b.Past()) Bad("a picture's header is cut off");
        Prepare(*jp, prev);
        return jp;
    }

    // ---- memory ----
    JobPtr NewJob() {
        std::lock_guard<std::mutex> g(m);
        for (size_t i = 0; i < spare.size(); ++i)
            if (spare[i].use_count() == 1) {
                JobPtr j = spare[i];
                j->h = Header{};
                j->f.reset();
                for (auto& r : j->refs) r.reset();
                j->cdfs.reset(); j->saved.reset();
                j->prev_segments = nullptr;
                j->bad = false; j->started = false;
                j->parsed.Reset(); j->deblocked.Reset(); j->cdefed.Reset();
                j->built.clear();
                return j;
            }
        auto j = std::make_shared<Job>();
        if (spare.size() < 6) spare.push_back(j);
        return j;
    }
    static void Allocate(Buffer& b, int w, int h, int bytes) {
        const ptrdiff_t stride = (w + 2 * kPad + 63) & ~63;
        const size_t need = static_cast<size_t>(stride) * static_cast<size_t>(h + 2 * kPad) * static_cast<size_t>(bytes) + 64;
        if (b.bytes.size() < need) b.bytes.resize(need);
        b.stride = stride;
        b.at = b.bytes.data() + (static_cast<size_t>(stride) * kPad + kPad) * static_cast<size_t>(bytes);
        b.at += -reinterpret_cast<uintptr_t>(b.at) & 15;
    }
    void Prepare(Job& j, const Frame* prev) {
        const Header& h = j.h;
        const Sequence& s = j.s;
        const int planes = s.mono ? 1 : 3, bytes = s.bit_depth > 8 ? 2 : 1;
        auto f = std::make_shared<Frame>();
        for (auto& old : frames)
            if (old.use_count() == 1) {
                for (int p = 0; p < 3; ++p) f->plane[p].bytes = std::move(old->plane[p].bytes);
                f->mvs = std::move(old->mvs); f->mv_refs = std::move(old->mv_refs); f->segments = std::move(old->segments);
                old = f;
                break;
            }
        if (f.use_count() == 1 && frames.size() < 16) frames.push_back(f);
        f->w = h.w; f->h = h.h; f->up_w = h.up_w; f->render_w = h.render_w; f->render_h = h.render_h; f->mi_cols = h.mi_cols; f->mi_rows = h.mi_rows;
        f->bits = s.bit_depth; f->sx = s.sx; f->sy = s.sy; f->planes = planes; f->type = h.type; f->order = h.order; f->id = h.id; f->showable = h.showable;
        std::copy(std::begin(h.order_hints), std::end(h.order_hints), f->order_hints);
        std::memcpy(f->gm, h.gm, sizeof f->gm);
        f->deltas = h.deltas; f->seg = h.seg; f->grain = h.grain;
        f->matrix = s.matrix; f->primaries = s.primaries; f->transfer = s.transfer; f->full_range = s.full_range;
        j.stride4 = (h.mi_cols + 31) & ~31;
        const size_t places = static_cast<size_t>(j.stride4) * static_cast<size_t>(h.mi_rows + 32);
        const bool cdef = h.cdef_bits || h.cdef_y[0][0] || h.cdef_y[0][1] || h.cdef_uv[0][0] || h.cdef_uv[0][1], lr = h.lr_type[0] || h.lr_type[1] || h.lr_type[2];
        j.cur_is_final = !cdef && !lr && !h.superres;
        j.cdef_is_final = cdef && !lr && !h.superres;
        j.rows_most = 0;
        const int sb4 = s.sb128 ? 32 : 16;
        for (int i = 0; i < h.tile_rows; ++i) j.rows_most = std::max(j.rows_most, (h.row_starts[i + 1] - h.row_starts[i] + sb4 - 1) / sb4);
        j.built.clear();
        for (int i = 0; builders.size() && i < j.rows_most * h.tile_cols * h.tile_rows; ++i) j.built.push_back(std::make_unique<Progress>());
        j.tile_rows.assign(static_cast<size_t>(h.tile_cols * h.tile_rows), 0);
        for (int p = 0; p < planes; ++p) {
            const int sx = p ? s.sx : 0, sy = p ? s.sy : 0, w = ((h.mi_cols * 4) >> sx) + 160, ht = ((h.mi_rows * 4) >> sy) + 160; // (blocks reach past the edges)
            Allocate(f->plane[p], std::max(w, ((h.up_w + sx) >> sx) + 16), ht, bytes);
            if (j.cur_is_final) { j.cur[p].at = f->plane[p].at; j.cur[p].stride = f->plane[p].stride; }
            else { Allocate(j.cur[p], w, ht, bytes); if (j.cdef_is_final) { j.cdef[p].at = f->plane[p].at; j.cdef[p].stride = f->plane[p].stride; } else if (cdef) Allocate(j.cdef[p], w, ht, bytes); }
            j.tx[p].assign(places, 0);
            j.unit_rows[p] = std::max((((h.h + sy) >> sy) + (h.lr_size[p] >> 1)) / h.lr_size[p], 1);
            j.unit_cols[p] = std::max((((h.up_w + sx) >> sx) + (h.lr_size[p] >> 1)) / h.lr_size[p], 1);
            j.units[p].assign(static_cast<size_t>(j.unit_rows[p] * j.unit_cols[p]), Lr{});
        }
        j.blocks.assign(places, nullptr);
        j.inter_tx.assign(places, 0);
        j.tx_types.assign(places, 0);
        j.segments.assign(places, 0);
        j.cdef_idx.assign(static_cast<size_t>((h.mi_cols + 15) >> 4) * static_cast<size_t>((h.mi_rows + 15) >> 4), -1);
        j.arena.clear();
        j.arena.resize(static_cast<size_t>(h.tile_cols * h.tile_rows));
        j.prev_segments = h.seg_enabled && prev && prev->mi_cols == h.mi_cols && prev->mi_rows == h.mi_rows && prev->segments.size() == places ? prev->segments.data() : nullptr;
        j.f = std::move(f);
        if (h.use_ref_mvs) MotionField(j);
    }
    // ---- 7.9: where the blocks of this picture were, by the vectors of those around it ----
    void MotionField(Job& j) {
        const Header& h = j.h;
        const Sequence& s = j.s;
        const int w8 = h.mi_cols >> 1, h8 = h.mi_rows >> 1;
        const size_t stride = static_cast<size_t>(j.stride4 >> 1);
        // Which pictures' motion counts is known first. What a vector points to is in the same 64 lines as where it was, so each 64 lines
        // are worked out by themselves, by as many threads as there are.
        struct Pass { const Frame* f; int sign; int factor[8]; i8 off[8]; }; // by reference of that picture; an offset of 0: left out
        std::array<Pass, 5> passes;
        int n = 0;
        const auto add = [&](int src, int sign) {
            const Frame& f = *j.refs[static_cast<size_t>(src - 1)];
            if (f.mi_rows != h.mi_rows || f.mi_cols != h.mi_cols || f.type == INTRA_ONLY_FRAME || f.type == KEY_FRAME) return false;
            const int to_cur = Dist(s, h.order_hints[src], h.order);
            Pass& p = passes[static_cast<size_t>(n++)];
            p = {&f, sign, {}, {}};
            for (int ref = INTRA_FRAME + 1; ref < 8; ++ref) {
                const int off = Dist(s, h.order_hints[src], f.order_hints[ref]);
                if (std::abs(to_cur) > 31 || off > 31 || off <= 0) continue;
                p.off[ref] = static_cast<i8>(off);
                p.factor[ref] = Clip3(-31, 31, to_cur * sign) * Div_Mult[off];
            }
            return true;
        };
        const Frame& last = *j.refs[0];
        if (last.order_hints[ALTREF_FRAME] != h.order_hints[GOLDEN_FRAME]) add(LAST_FRAME, -1);
        int left = 1;
        if (Dist(s, h.order_hints[BWDREF_FRAME], h.order) > 0 && add(BWDREF_FRAME, 1)) --left;
        if (Dist(s, h.order_hints[ALTREF2_FRAME], h.order) > 0 && add(ALTREF2_FRAME, 1)) --left;
        if (Dist(s, h.order_hints[ALTREF_FRAME], h.order) > 0 && left >= 0 && add(ALTREF_FRAME, 1)) --left;
        if (left >= 0) add(LAST2_FRAME, -1);
        j.field.assign(stride * static_cast<size_t>(h8 + 1), Projected{});
        if (!n) return;
        const auto lines = [&](int from, int to) {
            for (int k = 0; k < n; ++k) {
                const Pass& p = passes[static_cast<size_t>(k)];
                const Frame& f = *p.f;
                const int sign = p.sign;
                for (int y = from; y < to; ++y) {
                    const i8* const refs = &f.mv_refs[static_cast<size_t>(y) * stride];
                    const Mv* const mvs = &f.mvs[static_cast<size_t>(y) * stride];
                    const int top = y & ~7, bottom = std::min(top + 8, h8);
                    for (int x = 0; x < w8;) { // places beside each other are mostly of one block: together
                        const int ref = refs[x];
                        const Mv mv = mvs[x];
                        int end = x + 1;
                        if (ref <= INTRA_FRAME || !p.off[ref]) { while (end < w8 && refs[end] == ref) ++end; x = end; continue; }
                        while (end < w8 && refs[end] == ref && mvs[end] == mv) ++end;
                        const int factor = p.factor[ref]; // (at most 31 x 16384, and a vector's part 4095: 32 bits are enough)
                        const auto moved = [&](int v) { // Round2Signed by 14, then 6 bits towards zero
                            const int q = v * factor, d = std::min((std::abs(q) + 8192) >> 14, 16383) >> 6;
                            return q < 0 ? -sign * d : sign * d;
                        };
                        const int py = y + moved(mv.y), by = moved(mv.x);
                        if (py < top || py >= bottom) { x = end; continue; }
                        Projected* const to = &j.field[static_cast<size_t>(py) * stride];
                        const Projected what{mv, p.off[ref]};
                        while (x < end) { // those of eight places have the same bounds
                            const int base = x & ~7, last = std::min(end, base + 8), lo = std::max(x + by, std::max(base - 8, 0)), hi = std::min(last + by, std::min(base + 16, w8));
                            for (int px = lo; px < hi; ++px) to[px] = what;
                            x = last;
                        }
                    }
                }
            }
        };
        const int parts = std::min((h8 + 7) >> 3, pool.size() + 1), rows = (h8 + 7) >> 3;
        pool.Each(parts, [&](int k) { lines(rows * k / parts * 8, std::min(rows * (k + 1) / parts * 8, h8)); });
    }
    static void SaveMotion(Job& j) { // 7.19
        const Header& h = j.h;
        Frame& f = *j.f;
        const size_t stride = static_cast<size_t>(j.stride4 >> 1);
        const int w8 = h.mi_cols >> 1, h8 = h.mi_rows >> 1;
        f.mvs.assign(stride * static_cast<size_t>(h8 + 1), Mv{});
        f.mv_refs.assign(stride * static_cast<size_t>(h8 + 1), 0);
        if (h.intra) return;
        bool before[8] = {};
        for (int r = 1; r < 8; ++r) before[r] = Dist(j.s, h.order_hints[r], h.order) < 0;
        for (int y = 0; y < h8; ++y) {
            Block* const* const row = &j.blocks[static_cast<size_t>(2 * y + 1) * static_cast<size_t>(j.stride4)];
            Mv* const mvs = &f.mvs[static_cast<size_t>(y) * stride];
            i8* const refs = &f.mv_refs[static_cast<size_t>(y) * stride];
            for (int x = 0, end; x < w8; x = end) {
                const Block& b = *row[2 * x + 1];
                for (end = x + 1; end < w8 && row[2 * end + 1] == &b;) ++end;
                for (int k = 1; k >= 0; --k) // (the second one counts, if it does)
                    if (b.ref[k] > INTRA_FRAME && before[b.ref[k]] && std::abs(b.mv[k].y) <= 4095 && std::abs(b.mv[k].x) <= 4095) {
                        std::fill(mvs + x, mvs + end, b.mv[k]);
                        std::fill(refs + x, refs + end, b.ref[k]);
                        break;
                    }
            }
        }
    }

    // ---- tiles ----
    void ReadTiles(const u8* p, size_t n, std::vector<Av1Picture>& out) {
        if (!job) Bad("tiles without a header");
        Job& j = *job;
        const Header& h = j.h;
        const int all = h.tile_cols * h.tile_rows;
        Bits b{p, n};
        int first = 0, last = all - 1;
        if (all > 1 && b.B()) { first = static_cast<int>(b.F(h.tile_cols_log2 + h.tile_rows_log2)); last = static_cast<int>(b.F(h.tile_cols_log2 + h.tile_rows_log2)); }
        b.Align();
        size_t at = b.at / 8;
        if (first != tiles_done || last < first || last >= all) Bad("the order of the tiles");
        struct Piece { const u8* p; size_t n; int number; };
        std::vector<Piece> pieces;
        for (int i = first; i <= last; ++i) {
            size_t size = n > at ? n - at : 0;
            if (i != last) {
                size_t v = 0;
                for (int k = 0; k < h.tile_size_bytes; ++k) v |= static_cast<size_t>(at + static_cast<size_t>(k) < n ? p[at + static_cast<size_t>(k)] : 0) << (8 * k);
                at += static_cast<size_t>(h.tile_size_bytes);
                if (at + v + 1 > n) Bad("a tile is cut off");
                size = v + 1;
            }
            if (!size) Bad("a tile is empty");
            pieces.push_back({p + at, size, i});
            at += size;
        }
        if (!j.started && pool.size()) { Settle(pool.size() < 3 ? 1 : 6); j.started = true; Filter(job); } // (no more than three pictures at a time)
        std::mutex em;
        std::string error;
        const auto run = [&](int k) {
            const Piece& q = pieces[static_cast<size_t>(k)];
            const bool keep = q.number == h.update_tile && !h.no_end_update;
            try {
                const int row = q.number / h.tile_cols, col = q.number % h.tile_cols;
                if (j.s.bit_depth > 8) RunTile<u16>(row, col, q.number, q.p, q.n, keep);
                else RunTile<u8>(row, col, q.number, q.p, q.n, keep);
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> g(em);
                if (error.empty()) error = e.what();
                j.bad = true;
            }
        };
        pool.Each(static_cast<int>(pieces.size()), run);
        if (!error.empty()) Bad(error.c_str());
        tiles_done = last + 1;
        if (tiles_done == all) FinishPicture(out);
    }
    template <class P> void RunTile(int row, int col, int number, const u8* p, size_t n, bool keep) {
        auto reader = std::make_unique<Tile<P>>(*job, row, col, number);
        if (!builders.size()) { reader->Run(p, n, keep, {}); return; }
        // The rows are begun in their order, and wait only for rows before them and for pictures before this one: there is always one that can go on.
        reader->Run(p, n, keep, [&](int r, std::unique_ptr<Tape> tape) {
            builders.Do([j = job, row, col, number, r, tape = std::shared_ptr<Tape>(std::move(tape))]() mutable {
                if (!j->bad) {
                    thread_local std::unique_ptr<std::byte[]> place; // (half a megabyte of rooms, not to be had from the system for each row)
                    if (!place) place = std::make_unique_for_overwrite<std::byte[]>(std::max(sizeof(Tile<u8>), sizeof(Tile<u16>)) + 64);
                    auto* const t = new (reinterpret_cast<void*>((reinterpret_cast<uintptr_t>(place.get()) + 63) & ~uintptr_t{63})) Tile<P>(*j, row, col, number);
                    t->Row(r, *tape);
                    t->~Tile<P>();
                }
                j.reset();
            });
        });
    }
    // The filters, each stage a job of its own, or with few helpers all in one; without any when the whole picture is read.
    template <class P> static void Stage(Job& j, int k) { Filters<P> f(j); if (k == 3) f.Together(); else if (k == 0) f.Deblocking(); else if (k == 1) f.Cdefs(); else f.Rest(); }
    void Filter(const JobPtr& j) {
        const bool together = pool.size() < 3;
        for (int k = together ? 3 : 0; k < (together ? 4 : 3); ++k) {
            if ((k == 1 && (j->cur_is_final || !AnyCdef(*j))) || (k == 2 && (j->cur_is_final || j->cdef_is_final))) continue;
            { std::lock_guard<std::mutex> g(m); ++running; }
            pool.Do([this, j = JobPtr(j), k]() mutable {
                if (j->s.bit_depth > 8) Stage<u16>(*j, k); else Stage<u8>(*j, k);
                j.reset();
                std::lock_guard<std::mutex> g(m);
                --running;
                cv.notify_all();
            });
        }
    }
    static bool AnyCdef(const Job& j) { return Filters<u8>::CdefOn(j.h, j.s); }
    void FinishPicture(std::vector<Av1Picture>& out) {
        JobPtr j = std::move(job);
        job.reset();
        const Header& h = j->h;
        Frame& f = *j->f;
        f.cdfs = !h.no_end_update && j->saved ? std::shared_ptr<const Cdfs>(j->saved) : (j->cdfs->ClearCounts(), std::shared_ptr<const Cdfs>(j->cdfs));
        SaveMotion(*j);
        if (h.seg_enabled && !h.seg_update_map) { if (j->prev_segments) f.segments.assign(j->prev_segments, j->prev_segments + j->segments.size()); else f.segments.assign(j->segments.size(), 0); }
        else f.segments = j->segments;
        for (int i = 0; i < 8; ++i) if (h.refresh >> i & 1) slots[static_cast<size_t>(i)] = j->f;
        if (h.show) { pending.push_back({j->f, h.grain, tag}); shown = pending.back(); }
        if (!pool.size()) { Filter(j); }
        Give(out, !ahead ? 0 : builders.size() < 3 ? 1 : 2);
    }
    void Give(std::vector<Av1Picture>& out, size_t keep) {
        while (pending.size() > keep) { const Shown q = std::move(pending.front()); pending.pop_front(); Show(q.f, q.grain, q.tag, out); }
    }
    void Show(const FramePtr& f, const Grain& g, u64 t, std::vector<Av1Picture>& out) {
        f->WaitFor(INT_MAX);
        Av1Picture p;
        p.tag = t;
        p.width = static_cast<u32>(f->up_w); p.height = static_cast<u32>(f->h); p.bit_depth = static_cast<u32>(f->bits); p.mono = f->planes == 1;
        p.sub_x = static_cast<u32>(f->sx); p.sub_y = static_cast<u32>(f->sy);
        p.matrix = static_cast<u32>(f->matrix); p.primaries = static_cast<u32>(f->primaries); p.transfer = static_cast<u32>(f->transfer); p.full_range = f->full_range;
        if (grain_on && g.apply && (g.ny || g.ncb || g.ncr)) {
            auto bytes = std::make_shared<std::vector<u8>>();
            if (f->bits > 8) AddGrain<u16>(*f, g, *bytes, p); else AddGrain<u8>(*f, g, *bytes, p);
            p.keep = bytes;
        } else {
            for (int i = 0; i < f->planes; ++i) { p.plane[i] = f->plane[i].at; p.stride[i] = static_cast<u32>(f->plane[i].stride * (f->bits > 8 ? 2 : 1)); }
            p.keep = f;
        }
        out.push_back(std::move(p));
    }
    void ShowExisting(const Header& h, std::vector<Av1Picture>& out) {
        const FramePtr f = slots[static_cast<size_t>(h.existing)];
        if (!f) Bad("a picture to show that is not there");
        pending.push_back({f, f->grain, tag});
        shown = pending.back();
        Give(out, !ahead ? 0 : builders.size() < 3 ? 1 : 2);
        if (f->type == KEY_FRAME) { // everything starts again from it (7.21)
            for (auto& s : slots) s = f;
        }
    }

    void Unit(const u8* p, size_t n, std::vector<Av1Picture>& out) {
        while (n) {
            Bits b{p, n};
            b.F(1);
            const int type = static_cast<int>(b.F(4));
            const bool ext = b.B(), sized = b.B();
            b.F(1);
            temporal = spatial = 0;
            if (ext) { temporal = static_cast<int>(b.F(3)); spatial = static_cast<int>(b.F(2)); b.F(3); }
            size_t head = ext ? 2 : 1, size = n - std::min(n, head);
            if (sized) {
                size = 0;
                for (int i = 0; i < 8; ++i) { if (head >= n) Bad("a unit is cut off"); const u8 v = p[head++]; size |= size_t{v & 0x7Fu} << (7 * i); if (!(v & 0x80)) break; }
            }
            if (head > n || size > n - head) Bad("a unit is cut off");
            const u8* const d = p + head;
            p = d + size;
            n -= head + size;
            if (type != 1 && type != 2 && op_idc && ext && !((op_idc >> temporal & 1) && (op_idc >> (spatial + 8) & 1))) continue;
            Bits q{d, size};
            switch (type) {
            case 1: ReadSequence(q); break;
            case 2: Drop(); break;
            case 3: case 6: case 7: {
                if (!have_seq) Bad("a picture without a sequence header");
                if (type != 6 && job) break; // a copy of the header
                JobPtr j = ReadHeader(q);
                if (j->h.show_existing) { const Header h = j->h; j.reset(); ShowExisting(h, out); break; }
                Drop();
                left_out = hurry && j->h.show && !j->h.refresh && shown.f;
                if (left_out) { // (nothing is kept of such a picture: what comes after is as if it had been decoded)
                    j.reset();
                    ++left_out_so_far;
                    pending.push_back({shown.f, shown.grain, tag});
                    Give(out, !ahead ? 0 : builders.size() < 3 ? 1 : 2);
                    break;
                }
                job = std::move(j);
                tiles_done = 0;
                if (type == 6) { q.Align(); ReadTiles(d + q.at / 8, size - std::min(size, q.at / 8), out); }
                break;
            }
            case 4: if (!left_out) ReadTiles(d, size, out); break;
            default: break;
            }
        }
    }
};

Av1Decoder::Av1Decoder(int helpers) : impl_(std::make_unique<Impl>(helpers)) {}
Av1Decoder::~Av1Decoder() = default;
void Av1Decoder::Reset() { impl_->Reset(); }
void Av1Decoder::Hurry(bool on) { impl_->hurry = on; }
u64 Av1Decoder::LeftOut() const { return impl_->left_out_so_far; }
void Av1Decoder::SetGrain(bool on) { impl_->grain_on = on; }
void Av1Decoder::SetAhead(bool on) { impl_->ahead = on; }
size_t Av1Decoder::Held() const { return impl_->pending.size(); }
void Av1Decoder::TakeFinished(std::vector<Av1Picture>& out) {
    while (!impl_->pending.empty() && impl_->pending.front().f->rows.load(std::memory_order_acquire) == INT_MAX) impl_->Give(out, impl_->pending.size() - 1);
}
void Av1Decoder::Drain(std::vector<Av1Picture>& out) { impl_->Give(out, 0); }
std::string Av1Decoder::Decode(const u8* data, size_t size, std::vector<Av1Picture>& out, u64 tag) {
    impl_->tag = tag;
    try {
        impl_->Unit(data, size, out);
        return {};
    } catch (const std::exception& e) {
        impl_->Drop();
        return e.what();
    }
}
