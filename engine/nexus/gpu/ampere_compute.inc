    // ---- the Switch 2's class (0xC7C0): macros, launches by a scheduler, launch descriptions of version 3 ----
    // (This text is part of class Compute, engines.cpp.)
    const bool ampere_;
    bool pending_ = false;
    u32 macro_ = 0;
    std::vector<u32> params_;
    std::deque<u32> fifo_;
    AmpereShared& Shared(Ctx& c) { if (!c.ch.ampere_shared) c.ch.ampere_shared = std::make_shared<AmpereShared>(); return *c.ch.ampere_shared; }
    Exec FlushMacro(Ctx& c) {
        if (!pending_) return Exec::Done;
        pending_ = false;
        AmpereShared& s = Shared(c);
        fifo_.assign(params_.begin(), params_.end());
        params_.clear();
        const std::function<Exec(u32, u32)> send = [&](u32 m, u32 v) { return m >= 0x3800 ? c.Gap("a macro sent a macro call method " + Hex(m)) : Method(m, v, c); };
        const std::function<u32(u32)> read = [&](u32 m) { return regs_[m / 4]; };
        TuringMme::Machine x{fifo_, s.data, send, read};
        // (its own macros once it has loaded some, else the graphics class's; their starts likewise)
        TuringMme& mme = s.compute.loaded ? s.compute : s.graphics;
        const u32 keep = mme.start[macro_ & 0xFF], from = (s.compute_started ? s.compute : s.graphics).start[macro_ & 0xFF];
        mme.start[macro_ & 0xFF] = from;
        Exec stopped;
        const std::string why = mme.Run(macro_, x, stopped);
        mme.start[macro_ & 0xFF] = keep;
        fifo_.clear();
        if (stopped == Exec::Blocked) return c.Gap("a method sent by compute macro " + std::to_string(macro_) + " waits (semaphore or syncpoint)");
        return stopped != Exec::Done ? stopped : why.empty() ? Exec::Done : c.Gap("compute macro " + std::to_string(macro_) + " (from instruction " + std::to_string(from) + ") " + why);
    }
    bool MacroCall(u32 m, u32 v, Ctx& c, Exec& r) { // CALL_MME_MACRO(j), CALL_MME_DATA(j)
        if (!ampere_ || m < 0x3800 || m >= 0x4000) return false;
        const u32 j = (m - 0x3800) / 8;
        r = Exec::Done;
        if (!(m & 4)) {
            if (r = FlushMacro(c); r != Exec::Done) return true;
            pending_ = true;
            macro_ = j;
            params_.assign(1, v);
        } else if (!pending_ || macro_ != j) r = c.Gap("GPU channel error: CALL_MME_DATA for macro " + std::to_string(j) + " without its call");
        else params_.push_back(v);
        return true;
    }
    // The methods that only this class has. False: not one of them (or only recorded).
    bool AmpereMethod(u32 m, u32 v, Ctx& c, Exec& r) {
        AmpereShared& s = Shared(c);
        r = Exec::Done;
        switch (m) {
        case 0x114: s.compute.PointCode(v); return true;
        case 0x118: if (!s.compute.PutCode(v)) r = c.Gap("a macro past the instruction memory"); return true;
        case 0x11C: s.compute.start_at = v; return true;
        case 0x120: s.compute_started = true; if (!s.compute.PutStart(v)) r = c.Gap("a macro number past 255"); return true;
        case 0x168: // REPORT_SEMAPHORE_EXECUTE (fields: Maxwell3D::ReportExecute)
            r = Report((u64{regs_[0x164 / 4] & 0xFF} << 32) | regs_[0x160 / 4], u64{regs_[0x15C / 4]} << 32 | regs_[0x158 / 4], Bits(v, 1, 0), Bits(v, 11, 7), Bits(v, 14, 13), Bits(v, 27, 27),
                       Bits(v, 20, 20), Bits(v, 23, 21), Bits(v, 25, 24), c);
            return true;
        case 0x1B0C: // SET_REPORT_SEMAPHORE_D
            r = Report((u64{regs_[0x1B00 / 4] & 0xFF} << 32) | regs_[0x1B04 / 4], regs_[0x1B08 / 4], Bits(v, 1, 0), 0, Bits(v, 28, 28), false, Bits(v, 3, 3), Bits(v, 11, 9), Bits(v, 18, 17), c);
            return true;
        case 0x2B4: case 0x2B8: return true;
        case 0x2BC: r = v & 2 ? Signal(u64{regs_[0x2B4 / 4]} << 8, v & 1 ? 3 : 2, 1, c) : Exec::Done; return true; // SEND_SIGNALING_PCAS_B: INVALIDATE 0, SCHEDULE 1
        case 0x2C0: r = Signal(u64{regs_[0x2B4 / 4]} << 8, Bits(v, 3, 0), Bits(v, 23, 14) + 1, c); return true;
        case 0x41C: { // the last of LOAD_INLINE_QMD_DATA: the launch description goes to its address, and runs
            const u64 at = (u64{regs_[0x318 / 4]} << 32 | regs_[0x31C / 4]) << 8;
            if (!c.as.Write(at, &regs_[0x320 / 4], 256)) { r = c.Gap("GPU channel error: an inline QMD for unmapped GPU address " + Hex(at)); return true; }
            // (SET_QMD_VIRTUALIZATION_CONTROL SEND_PCAS_ENABLE; else unless it says REQUIRE_SCHEDULING_PCAS)
            if ((regs_[0x29C / 4] >> 24 & 1) || !(regs_[0x320 / 4 + 4] >> 12 & 1)) r = Signal(at, 3, 1, c);
            return true;
        }
        default:
            if (m >= 0x320 && m < 0x41C) return true; // LOAD_INLINE_QMD_DATA
            return TuringMmeDma(m, v, regs_, s, fifo_, c, r);
        }
    }
    Exec Report(u64 addr, u64 payload, u32 op, u32 report, u32 size, bool wide, bool reduce, u32 reduction, u32 format, Ctx& c) {
        if (op != 0 && op != 2) return c.Gap("compute report semaphore operation " + std::to_string(op));
        if (report && report != 0x14) return c.Gap("compute report " + std::to_string(report)); // (0x14: the time)
        if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
        bool ok;
        if (reduce) {
            static constexpr u32 kReduce[8] = {5, 0, 1, 6, 7, 3, 4, 2};
            if (wide || format > 1) return c.Gap("compute report semaphore reduction of 64 bits or format " + std::to_string(format));
            ok = semaphore::Reduce(c.gpu, c.as, addr, static_cast<u32>(payload), kReduce[reduction], format == 1);
        } else ok = wide || size == 2 ? semaphore::Release64(c.gpu, c.as, addr, payload, size == 0) : semaphore::Release(c.gpu, c.as, addr, static_cast<u32>(payload), size == 0);
        return ok ? Exec::Done : c.Gap("GPU channel error: compute report semaphore at unmapped GPU address " + Hex(addr));
    }
    // What PCAS methods tell the hardware's scheduler of a launch description (clc7c0.h PCAS_ACTION): 2 schedule, 3 read it
    // anew and schedule, 7 and 12 one or more things fewer or more to wait for. A launch that ends may do the same to
    // another. A count that comes before the description is loaded is kept for it (as games send them; Lichii).
    Exec Signal(u64 address, u32 action, u32 count, Ctx& c) {
        struct Next { u64 address; u32 action, count; };
        std::deque<Next> todo{{address, action, count}};
        for (u32 n = 0; !todo.empty(); ++n) {
            if (n > 4096) return c.Gap("a chain of more than 4096 compute launches");
            const Next x = todo.front();
            todo.pop_front();
            Gpu::Launch& l = c.gpu.launches[x.address];
            u32 q[64];
            switch (x.action) {
            case 0: case 1: case 8: continue; // NOP, INVALIDATE, PREFETCH
            case 2: case 3: case 9: case 0xA: case 0xB:
                if (l.loaded && !l.done && (x.action == 2 || x.action == 9)) { l.scheduled = true; break; }
                if (!c.as.Read(x.address, q, sizeof q)) return c.Gap("GPU channel error: QMD at unmapped GPU address " + Hex(x.address));
                l.waits_for = static_cast<i32>(DescriptorBits(q, 157, 142)) + l.early; // DEPENDENCE_COUNTER
                l.early = 0;
                l.loaded = l.scheduled = true;
                l.done = false;
                break;
            case 7: case 0xC: {
                const i32 by = x.action == 7 ? -static_cast<i32>(x.count) : static_cast<i32>(x.count);
                if (!l.loaded || l.done) { l.early += by; continue; }
                l.waits_for += by;
                break;
            }
            default: return c.Gap("compute PCAS action " + std::to_string(x.action));
            }
            if (!l.loaded || !l.scheduled || l.done || l.waits_for > 0) continue;
            if (l.waits_for < 0) return c.Gap("a compute launch with fewer than no dependencies");
            l.done = true;
            if (!c.as.Read(x.address, q, sizeof q)) return c.Gap("GPU channel error: QMD at unmapped GPU address " + Hex(x.address)); // (now: programs change one that still waits)
            if (const Exec e = Launch3(q, c); e != Exec::Done) return e;
            if (c.gpu.launches.size() > 8192) std::erase_if(c.gpu.launches, [](const auto& k) { return k.second.done && !k.second.early; });
            // DEPENDENT_QMD0_ENABLE, _ACTION (1 schedule, 3 read and schedule, 4 one dependency fewer), _POINTER
            if (DescriptorBits(q, 517, 517)) return c.Gap("a compute launch with a second dependent one");
            if (DescriptorBits(q, 512, 512)) {
                const u32 what = DescriptorBits(q, 515, 513);
                if (what != 1 && what != 3 && what != 4) return c.Gap("a dependent compute launch's action " + std::to_string(what));
                todo.push_back({u64{q[15]} << 8, what == 4 ? 7u : what == 3 ? 3u : 2u, 1});
            }
        }
        return Exec::Done;
    }
    // A launch description of version 03_00 (clc7c0qmd.h).
    Exec Launch3(const u32* q, Ctx& c) {
        const auto F = [q](u32 hi, u32 lo) { return DescriptorBits(q, hi, lo); };
        if (F(583, 580) != 3 || F(579, 576)) return c.Gap("compute launch: QMD version " + std::to_string(F(583, 580)) + "." + std::to_string(F(579, 576)) + " (03_00 is supported)");
        if (F(136, 136)) return c.Gap("compute launch: a queue");
        ComputeCall call;
        call.grid[0] = F(415, 384); call.grid[1] = F(431, 416); call.grid[2] = F(463, 448);
        bool on = true;
        if (const Exec e = RenderEnabled(regs_, 0x1550, 0x1944, c, on); e != Exec::Done) return e;
        if (on && call.grid[0] && call.grid[1] && call.grid[2]) {
            if (F(1623, 1600)) return c.Gap("compute launch: SHADER_LOCAL_MEMORY_HIGH_SIZE (call-return stack memory)");
            for (u32 i = 0; i < 8; ++i) {
                ConstantBufferBinding& b = call.cbufs[i];
                b.valid = F(640 + i, 640 + i);
                b.address = (u64{F(1072 + i * 64, 1056 + i * 64)} << 32) | F(1055 + i * 64, 1024 + i * 64);
                b.size = F(1087 + i * 64, 1075 + i * 64) << 4;
            }
            shader::StageInterface iface;
            iface.ampere = true;
            iface.compute_block[0] = F(607, 592); iface.compute_block[1] = F(623, 608); iface.compute_block[2] = F(639, 624);
            iface.compute_local_bytes = F(759, 736);
            iface.compute_shared_bytes = F(561, 544);
            call.sampler_via_header = F(382, 382);
            if (const Exec e = Start((u64{F(1584, 1568)} << 32) | F(1567, 1536), call, iface, c); e != Exec::Done) return e;
        }
        for (u32 at : {24u, 28u, 52u}) { // RELEASE0..2: address, flags, 64 bits of payload
            const u32 f = q[at + 1], payload = q[at + 2], size = f >> 30;
            if (!(f >> 23 & 1)) continue;
            const u64 addr = (u64{f & 0xFF} << 32) | q[at];
            if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
            bool ok;
            if (f >> 26 & 1) {
                static constexpr u32 kReduce[8] = {5, 0, 1, 6, 7, 3, 4, 2};
                if ((f >> 24 & 3) > 1 || (f >> 29 & 1)) return c.Gap("compute launch: a semaphore reduction of 64 bits or format " + std::to_string(f >> 24 & 3));
                ok = semaphore::Reduce(c.gpu, c.as, addr, payload, kReduce[f >> 20 & 7], (f >> 24 & 3) == 1);
            } else if ((f >> 29 & 1) || size == 2) ok = semaphore::Release64(c.gpu, c.as, addr, u64{q[at + 3]} << 32 | payload, size == 0);
            else {
                u32 now = 0;
                // one word, with a barrier (bit 19): queues count ended launches so, others move the word on too, and it must not go back (Lichii)
                if (size == 1 && (f >> 19 & 1) && c.as.Read(addr, &now, 4) && static_cast<i32>(now - payload) > 0) continue;
                ok = semaphore::Release(c.gpu, c.as, addr, payload, size == 0);
            }
            if (!ok) return c.Gap("GPU channel error: compute semaphore release at unmapped GPU address " + Hex(addr));
        }
        return Exec::Done;
    }
