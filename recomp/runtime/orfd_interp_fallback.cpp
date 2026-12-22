#include "orfd_hal.hpp"

#include <cstdio>

namespace orfd::recomp {

namespace {

inline uint8_t get_r8(const CpuState& c, int r) {
    switch (r & 7) {
        case 0: return c.al(); case 1: return c.cl(); case 2: return c.dl(); case 3: return c.bl();
        case 4: return c.ah(); case 5: return c.ch(); case 6: return c.dh(); default: return c.bh();
    }
}
inline void set_r8(CpuState& c, int r, uint8_t v) {
    switch (r & 7) {
        case 0: c.set_al(v); break; case 1: c.set_cl(v); break; case 2: c.set_dl(v); break; case 3: c.set_bl(v); break;
        case 4: c.set_ah(v); break; case 5: c.set_ch(v); break; case 6: c.set_dh(v); break; default: c.set_bh(v); break;
    }
}
inline uint16_t get_r16(const CpuState& c, int r) {
    switch (r & 7) {
        case 0: return c.ax(); case 1: return c.cx(); case 2: return c.dx(); case 3: return c.bx();
        case 4: return c.sp(); case 5: return c.bp(); case 6: return c.si(); default: return c.di();
    }
}
inline void set_r16(CpuState& c, int r, uint16_t v) {
    switch (r & 7) {
        case 0: c.set_ax(v); break; case 1: c.set_cx(v); break; case 2: c.set_dx(v); break; case 3: c.set_bx(v); break;
        case 4: c.set_sp(v); break; case 5: c.set_bp(v); break; case 6: c.set_si(v); break; default: c.set_di(v); break;
    }
}
inline uint16_t get_sreg(const CpuState& c, int r) {
    switch (r & 3) {
        case 0: return c.es; case 1: return c.cs; case 2: return c.ss; default: return c.ds;
    }
}
inline void set_sreg(CpuState& c, int r, uint16_t v) {
    switch (r & 3) {
        case 0: c.es = v; break; case 1: c.cs = v; break; case 2: c.ss = v; break; default: c.ds = v; break;
    }
}

inline bool eval_cc(const CpuState& c, int cc) {
    switch (cc & 15) {
        case 0x0: return c.cond_o();  case 0x1: return c.cond_no();
        case 0x2: return c.cond_b();  case 0x3: return c.cond_ae();
        case 0x4: return c.cond_e();  case 0x5: return c.cond_ne();
        case 0x6: return c.cond_be(); case 0x7: return c.cond_a();
        case 0x8: return c.cond_s();  case 0x9: return c.cond_ns();
        case 0xA: return c.cond_p();  case 0xB: return c.cond_np();
        case 0xC: return c.cond_l();  case 0xD: return c.cond_ge();
        case 0xE: return c.cond_le(); default:  return c.cond_g();
    }
}

inline uint8_t alu8(CpuState& c, int op, uint8_t a, uint8_t b) {
    switch (op & 7) {
        case 0: return op_add8(c, a, b);
        case 1: return op_logic8(c, static_cast<uint8_t>(a | b));
        case 2: return op_adc8(c, a, b);
        case 3: return op_sbb8(c, a, b);
        case 4: return op_logic8(c, static_cast<uint8_t>(a & b));
        case 5: return op_sub8(c, a, b);
        case 6: return op_logic8(c, static_cast<uint8_t>(a ^ b));
        default: (void)op_sub8(c, a, b); return a;
    }
}
inline uint16_t alu16(CpuState& c, int op, uint16_t a, uint16_t b) {
    switch (op & 7) {
        case 0: return op_add16(c, a, b);
        case 1: return op_logic16(c, static_cast<uint16_t>(a | b));
        case 2: return op_adc16(c, a, b);
        case 3: return op_sbb16(c, a, b);
        case 4: return op_logic16(c, static_cast<uint16_t>(a & b));
        case 5: return op_sub16(c, a, b);
        case 6: return op_logic16(c, static_cast<uint16_t>(a ^ b));
        default: (void)op_sub16(c, a, b); return a;
    }
}
inline uint8_t shift8(CpuState& c, int op, uint8_t v, uint8_t cnt) {
    switch (op & 7) {
        case 0: return op_rol8(c, v, cnt);
        case 1: return op_ror8(c, v, cnt);
        case 2: return op_rcl8(c, v, cnt);
        case 3: return op_rcr8(c, v, cnt);
        case 4: case 6: return op_shl8(c, v, cnt);
        case 5: return op_shr8(c, v, cnt);
        default: return op_sar8(c, v, cnt);
    }
}
inline uint16_t shift16(CpuState& c, int op, uint16_t v, uint8_t cnt) {
    switch (op & 7) {
        case 0: return op_rol16(c, v, cnt);
        case 1: return op_ror16(c, v, cnt);
        case 2: return op_rcl16(c, v, cnt);
        case 3: return op_rcr16(c, v, cnt);
        case 4: case 6: return op_shl16(c, v, cnt);
        case 5: return op_shr16(c, v, cnt);
        default: return op_sar16(c, v, cnt);
    }
}

struct ModRm {
    int mod = 0, reg = 0, rm = 0;
    uint16_t seg = 0, ea = 0;
};

} // namespace

// Clean-room 16-bit x86 safety fallback interpreter.
// Only invoked if an indirect jump/call ever targets an address not in the static lifted table.
// Executes instructions directly from conventional RAM until returning to a lifted target or RET/RETF!
bool Machine::fallback_interpret(uint16_t cs, uint16_t ip) {
    const uint32_t key = (static_cast<uint32_t>(cs) << 16) | ip;
    if (!logged_missing_targets_[key]) {
        logged_missing_targets_[key] = true;
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      "FALLBACK_INTERP module=%s cs=0x%04x ip=0x%04x rel_lin=0x%05x",
                      active_module ? active_module->name : "?",
                      cs, ip, static_cast<unsigned>(((static_cast<uint32_t>(cs - kLoadSeg) << 4) + ip)));
        log_msg(buf);
    }

    CpuState& c = cpu;
    c.cs = cs;
    c.ip = ip;

    auto f8 = [&]() -> uint8_t {
        uint8_t v = mem_r8(c.cs, c.ip);
        c.ip = static_cast<uint16_t>(c.ip + 1);
        return v;
    };
    auto f16 = [&]() -> uint16_t {
        uint8_t lo = f8();
        uint8_t hi = f8();
        return static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8));
    };

    for (uint32_t step = 0; step < 500000u && !c.halt_module && !quit_requested; ++step) {
        if ((step & 0xFFFu) == 0xFFFu) poll_yield_at(c.cs, c.ip);

        int seg_ov = -1;
        int rep = 0; // 1=rep/repe, 2=repne
        uint8_t op = 0;
        for (int p = 0; p < 6; ++p) {
            op = f8();
            if (op == 0x26) seg_ov = 0;
            else if (op == 0x2E) seg_ov = 1;
            else if (op == 0x36) seg_ov = 2;
            else if (op == 0x3E) seg_ov = 3;
            else if (op == 0xF2) rep = 2;
            else if (op == 0xF3) rep = 1;
            else if (op == 0xF0) continue; // LOCK
            else break;
        }
        const uint16_t st_seg = (seg_ov >= 0) ? get_sreg(c, seg_ov) : c.ds;

        auto dec_modrm = [&]() -> ModRm {
            ModRm m{};
            uint8_t b = f8();
            m.mod = (b >> 6) & 3;
            m.reg = (b >> 3) & 7;
            m.rm = b & 7;
            if (m.mod == 3) return m;
            uint16_t disp = 0;
            bool use_ss = false;
            if (m.mod == 0 && m.rm == 6) {
                m.ea = f16();
            } else {
                switch (m.rm) {
                    case 0: m.ea = static_cast<uint16_t>(c.bx() + c.si()); break;
                    case 1: m.ea = static_cast<uint16_t>(c.bx() + c.di()); break;
                    case 2: m.ea = static_cast<uint16_t>(c.bp() + c.si()); use_ss = true; break;
                    case 3: m.ea = static_cast<uint16_t>(c.bp() + c.di()); use_ss = true; break;
                    case 4: m.ea = c.si(); break;
                    case 5: m.ea = c.di(); break;
                    case 6: m.ea = c.bp(); use_ss = true; break;
                    default: m.ea = c.bx(); break;
                }
                if (m.mod == 1) disp = static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(f8())));
                else if (m.mod == 2) disp = f16();
                m.ea = static_cast<uint16_t>(m.ea + disp);
            }
            m.seg = (seg_ov >= 0) ? get_sreg(c, seg_ov) : (use_ss ? c.ss : c.ds);
            return m;
        };
        auto rm_r8 = [&](const ModRm& m) -> uint8_t { return m.mod == 3 ? get_r8(c, m.rm) : mem_r8(m.seg, m.ea); };
        auto rm_w8 = [&](const ModRm& m, uint8_t v) { if (m.mod == 3) set_r8(c, m.rm, v); else mem_w8(m.seg, m.ea, v); };
        auto rm_r16 = [&](const ModRm& m) -> uint16_t { return m.mod == 3 ? get_r16(c, m.rm) : mem_r16(m.seg, m.ea); };
        auto rm_w16 = [&](const ModRm& m, uint16_t v) { if (m.mod == 3) set_r16(c, m.rm, v); else mem_w16(m.seg, m.ea, v); };

        // ALU 00..3F
        if ((op & 0xC4) == 0x00 && (op & 7) < 6) {
            const int aop = (op >> 3) & 7;
            const int low = op & 7;
            if (low == 0) { auto m = dec_modrm(); uint8_t r = alu8(c, aop, rm_r8(m), get_r8(c, m.reg)); if (aop != 7) rm_w8(m, r); }
            else if (low == 1) { auto m = dec_modrm(); uint16_t r = alu16(c, aop, rm_r16(m), get_r16(c, m.reg)); if (aop != 7) rm_w16(m, r); }
            else if (low == 2) { auto m = dec_modrm(); uint8_t r = alu8(c, aop, get_r8(c, m.reg), rm_r8(m)); if (aop != 7) set_r8(c, m.reg, r); }
            else if (low == 3) { auto m = dec_modrm(); uint16_t r = alu16(c, aop, get_r16(c, m.reg), rm_r16(m)); if (aop != 7) set_r16(c, m.reg, r); }
            else if (low == 4) { uint8_t r = alu8(c, aop, c.al(), f8()); if (aop != 7) c.set_al(r); }
            else { uint16_t r = alu16(c, aop, c.ax(), f16()); if (aop != 7) c.set_ax(r); }
            continue;
        }

        switch (op) {
            case 0x06: push16(c.es); break;
            case 0x07: c.es = pop16(); break;
            case 0x0E: push16(c.cs); break;
            case 0x16: push16(c.ss); break;
            case 0x17: c.ss = pop16(); break;
            case 0x1E: push16(c.ds); break;
            case 0x1F: c.ds = pop16(); break;
            case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
                set_r16(c, op - 0x40, op_inc16(c, get_r16(c, op - 0x40))); break;
            case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
                set_r16(c, op - 0x48, op_dec16(c, get_r16(c, op - 0x48))); break;
            case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
                push16(get_r16(c, op - 0x50)); break;
            case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                set_r16(c, op - 0x58, pop16()); break;
            case 0x60: { uint16_t sp0 = c.sp(); push16(c.ax()); push16(c.cx()); push16(c.dx()); push16(c.bx()); push16(sp0); push16(c.bp()); push16(c.si()); push16(c.di()); break; }
            case 0x61: { c.set_di(pop16()); c.set_si(pop16()); c.set_bp(pop16()); (void)pop16(); c.set_bx(pop16()); c.set_dx(pop16()); c.set_cx(pop16()); c.set_ax(pop16()); break; }
            case 0x68: push16(f16()); break;
            case 0x6A: push16(static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(f8())))); break;
            case 0x69: case 0x6B: {
                auto m = dec_modrm();
                int32_t imm = (op == 0x69) ? static_cast<int16_t>(f16()) : static_cast<int8_t>(f8());
                int32_t r = static_cast<int32_t>(static_cast<int16_t>(rm_r16(m))) * imm;
                c.cf = c.of = (r != static_cast<int32_t>(static_cast<int16_t>(r)));
                set_r16(c, m.reg, static_cast<uint16_t>(r));
                break;
            }
            case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
            case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
                int8_t rel = static_cast<int8_t>(f8());
                if (eval_cc(c, op - 0x70)) c.ip = static_cast<uint16_t>(c.ip + rel);
                break;
            }
            case 0x80: case 0x82: { auto m = dec_modrm(); uint8_t r = alu8(c, m.reg, rm_r8(m), f8()); if (m.reg != 7) rm_w8(m, r); break; }
            case 0x81: { auto m = dec_modrm(); uint16_t r = alu16(c, m.reg, rm_r16(m), f16()); if (m.reg != 7) rm_w16(m, r); break; }
            case 0x83: { auto m = dec_modrm(); uint16_t imm = static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(f8()))); uint16_t r = alu16(c, m.reg, rm_r16(m), imm); if (m.reg != 7) rm_w16(m, r); break; }
            case 0x84: { auto m = dec_modrm(); (void)op_logic8(c, static_cast<uint8_t>(rm_r8(m) & get_r8(c, m.reg))); break; }
            case 0x85: { auto m = dec_modrm(); (void)op_logic16(c, static_cast<uint16_t>(rm_r16(m) & get_r16(c, m.reg))); break; }
            case 0x86: { auto m = dec_modrm(); uint8_t t = rm_r8(m); rm_w8(m, get_r8(c, m.reg)); set_r8(c, m.reg, t); break; }
            case 0x87: { auto m = dec_modrm(); uint16_t t = rm_r16(m); rm_w16(m, get_r16(c, m.reg)); set_r16(c, m.reg, t); break; }
            case 0x88: { auto m = dec_modrm(); rm_w8(m, get_r8(c, m.reg)); break; }
            case 0x89: { auto m = dec_modrm(); rm_w16(m, get_r16(c, m.reg)); break; }
            case 0x8A: { auto m = dec_modrm(); set_r8(c, m.reg, rm_r8(m)); break; }
            case 0x8B: { auto m = dec_modrm(); set_r16(c, m.reg, rm_r16(m)); break; }
            case 0x8C: { auto m = dec_modrm(); rm_w16(m, get_sreg(c, m.reg)); break; }
            case 0x8D: { auto m = dec_modrm(); set_r16(c, m.reg, m.ea); break; }
            case 0x8E: { auto m = dec_modrm(); set_sreg(c, m.reg, rm_r16(m)); break; }
            case 0x8F: { auto m = dec_modrm(); rm_w16(m, pop16()); break; }
            case 0x90: break; // NOP
            case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
                uint16_t t = c.ax(); c.set_ax(get_r16(c, op - 0x90)); set_r16(c, op - 0x90, t); break;
            }
            case 0x98: c.set_ah((c.al() & 0x80u) ? 0xFFu : 0x00u); break;
            case 0x99: c.set_dx((c.ax() & 0x8000u) ? 0xFFFFu : 0x0000u); break;
            case 0x9A: { // CALL far imm16:imm16 -> hand back to lifted dispatcher!
                uint16_t tip = f16(), tcs = f16();
                call_far_indirect(tcs, tip, c.cs, c.ip);
                break;
            }
            case 0x9C: push16(c.pack_flags()); break;
            case 0x9D: c.unpack_flags(pop16()); break;
            case 0x9E: { uint16_t f = (c.pack_flags() & 0xFF00u) | c.ah(); c.unpack_flags(f); break; }
            case 0x9F: c.set_ah(static_cast<uint8_t>(c.pack_flags() & 0xFFu)); break;
            case 0xA0: c.set_al(mem_r8(st_seg, f16())); break;
            case 0xA1: c.set_ax(mem_r16(st_seg, f16())); break;
            case 0xA2: mem_w8(st_seg, f16(), c.al()); break;
            case 0xA3: mem_w16(st_seg, f16(), c.ax()); break;
            case 0xA4:
                if (rep) rep_movsb(st_seg);
                else { mem_w8(c.es, c.di(), mem_r8(st_seg, c.si())); c.set_si(static_cast<uint16_t>(c.si() + (c.df ? -1 : 1))); c.set_di(static_cast<uint16_t>(c.di() + (c.df ? -1 : 1))); }
                break;
            case 0xA5:
                if (rep) rep_movsw(st_seg);
                else { mem_w16(c.es, c.di(), mem_r16(st_seg, c.si())); c.set_si(static_cast<uint16_t>(c.si() + (c.df ? -2 : 2))); c.set_di(static_cast<uint16_t>(c.di() + (c.df ? -2 : 2))); }
                break;
            case 0xA8: (void)op_logic8(c, static_cast<uint8_t>(c.al() & f8())); break;
            case 0xA9: (void)op_logic16(c, static_cast<uint16_t>(c.ax() & f16())); break;
            case 0xAA:
                if (rep) rep_stosb();
                else { mem_w8(c.es, c.di(), c.al()); c.set_di(static_cast<uint16_t>(c.di() + (c.df ? -1 : 1))); }
                break;
            case 0xAB:
                if (rep) rep_stosw();
                else { mem_w16(c.es, c.di(), c.ax()); c.set_di(static_cast<uint16_t>(c.di() + (c.df ? -2 : 2))); }
                break;
            case 0xAC:
                c.set_al(mem_r8(st_seg, c.si())); c.set_si(static_cast<uint16_t>(c.si() + (c.df ? -1 : 1))); break;
            case 0xAD:
                c.set_ax(mem_r16(st_seg, c.si())); c.set_si(static_cast<uint16_t>(c.si() + (c.df ? -2 : 2))); break;
            case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
                set_r8(c, op - 0xB0, f8()); break;
            case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
                set_r16(c, op - 0xB8, f16()); break;
            case 0xC0: { auto m = dec_modrm(); rm_w8(m, shift8(c, m.reg, rm_r8(m), f8())); break; }
            case 0xC1: { auto m = dec_modrm(); rm_w16(m, shift16(c, m.reg, rm_r16(m), f8())); break; }
            case 0xC2: { uint16_t imm = f16(); c.ip = pop16(); c.set_sp(static_cast<uint16_t>(c.sp() + imm)); return true; }
            case 0xC3: c.ip = pop16(); return true;
            case 0xC4: { auto m = dec_modrm(); set_r16(c, m.reg, mem_r16(m.seg, m.ea)); c.es = mem_r16(m.seg, static_cast<uint16_t>(m.ea + 2)); break; }
            case 0xC5: { auto m = dec_modrm(); set_r16(c, m.reg, mem_r16(m.seg, m.ea)); c.ds = mem_r16(m.seg, static_cast<uint16_t>(m.ea + 2)); break; }
            case 0xC6: { auto m = dec_modrm(); rm_w8(m, f8()); break; }
            case 0xC7: { auto m = dec_modrm(); rm_w16(m, f16()); break; }
            case 0xC8: { uint16_t alloc = f16(); (void)f8(); push16(c.bp()); c.set_bp(c.sp()); c.set_sp(static_cast<uint16_t>(c.sp() - alloc)); break; }
            case 0xC9: c.set_sp(c.bp()); c.set_bp(pop16()); break;
            case 0xCA: { uint16_t imm = f16(); uint16_t rip = pop16(), rcs = pop16(); c.set_sp(static_cast<uint16_t>(c.sp() + imm)); c.cs = rcs; c.ip = rip; return true; }
            case 0xCB: { uint16_t rip = pop16(), rcs = pop16(); c.cs = rcs; c.ip = rip; return true; }
            case 0xCD: handle_int(f8()); break;
            case 0xCF: { uint16_t rip = pop16(), rcs = pop16(), rf = pop16(); c.unpack_flags(rf); c.cs = rcs; c.ip = rip; return true; }
            case 0xD0: { auto m = dec_modrm(); rm_w8(m, shift8(c, m.reg, rm_r8(m), 1)); break; }
            case 0xD1: { auto m = dec_modrm(); rm_w16(m, shift16(c, m.reg, rm_r16(m), 1)); break; }
            case 0xD2: { auto m = dec_modrm(); rm_w8(m, shift8(c, m.reg, rm_r8(m), c.cl())); break; }
            case 0xD3: { auto m = dec_modrm(); rm_w16(m, shift16(c, m.reg, rm_r16(m), c.cl())); break; }
            case 0xE2: { int8_t rel = static_cast<int8_t>(f8()); c.set_cx(static_cast<uint16_t>(c.cx() - 1)); if (c.cx() != 0) c.ip = static_cast<uint16_t>(c.ip + rel); break; }
            case 0xE3: { int8_t rel = static_cast<int8_t>(f8()); if (c.cx() == 0) c.ip = static_cast<uint16_t>(c.ip + rel); break; }
            case 0xE8: { int16_t rel = static_cast<int16_t>(f16()); uint16_t tip = static_cast<uint16_t>(c.ip + rel); call_near_indirect(tip, c.ip); break; }
            case 0xE9: { int16_t rel = static_cast<int16_t>(f16()); c.ip = static_cast<uint16_t>(c.ip + rel); break; }
            case 0xEA: { uint16_t tip = f16(), tcs = f16(); jump_dispatch(tcs, tip); return false; }
            case 0xEB: { int8_t rel = static_cast<int8_t>(f8()); c.ip = static_cast<uint16_t>(c.ip + rel); break; }
            case 0xEC: c.set_al(io_in8(c.dx())); break;
            case 0xED: c.set_ax(io_in16(c.dx())); break;
            case 0xEE: io_out8(c.dx(), c.al()); break;
            case 0xEF: io_out16(c.dx(), c.ax()); break;
            case 0xF5: c.cf = !c.cf; break;
            case 0xF6: {
                auto m = dec_modrm();
                uint8_t v = rm_r8(m);
                if (m.reg == 0 || m.reg == 1) (void)op_logic8(c, static_cast<uint8_t>(v & f8()));
                else if (m.reg == 2) rm_w8(m, static_cast<uint8_t>(~v));
                else if (m.reg == 3) { uint8_t r = op_sub8(c, 0, v); c.cf = (v != 0); rm_w8(m, r); }
                else if (m.reg == 4) { uint16_t r = static_cast<uint16_t>(c.al()) * v; c.set_ax(r); c.cf = c.of = (c.ah() != 0); }
                else if (m.reg == 5) { int16_t r = static_cast<int16_t>(static_cast<int8_t>(c.al())) * static_cast<int8_t>(v); c.set_ax(static_cast<uint16_t>(r)); c.cf = c.of = (r != static_cast<int16_t>(static_cast<int8_t>(r))); }
                else if (m.reg == 6 && v) { uint16_t n = c.ax(); c.set_al(static_cast<uint8_t>(n / v)); c.set_ah(static_cast<uint8_t>(n % v)); }
                else if (m.reg == 7 && v) { int16_t n = static_cast<int16_t>(c.ax()); int8_t d = static_cast<int8_t>(v); c.set_al(static_cast<uint8_t>(n / d)); c.set_ah(static_cast<uint8_t>(n % d)); }
                break;
            }
            case 0xF7: {
                auto m = dec_modrm();
                uint16_t v = rm_r16(m);
                if (m.reg == 0 || m.reg == 1) (void)op_logic16(c, static_cast<uint16_t>(v & f16()));
                else if (m.reg == 2) rm_w16(m, static_cast<uint16_t>(~v));
                else if (m.reg == 3) { uint16_t r = op_sub16(c, 0, v); c.cf = (v != 0); rm_w16(m, r); }
                else if (m.reg == 4) { uint32_t r = static_cast<uint32_t>(c.ax()) * v; c.set_ax(static_cast<uint16_t>(r)); c.set_dx(static_cast<uint16_t>(r >> 16)); c.cf = c.of = (c.dx() != 0); }
                else if (m.reg == 5) { int32_t r = static_cast<int32_t>(static_cast<int16_t>(c.ax())) * static_cast<int16_t>(v); c.set_ax(static_cast<uint16_t>(r)); c.set_dx(static_cast<uint16_t>(r >> 16)); c.cf = c.of = (r != static_cast<int32_t>(static_cast<int16_t>(r))); }
                else if (m.reg == 6 && v) { uint32_t n = (static_cast<uint32_t>(c.dx()) << 16) | c.ax(); c.set_ax(static_cast<uint16_t>(n / v)); c.set_dx(static_cast<uint16_t>(n % v)); }
                else if (m.reg == 7 && v) { int32_t n = static_cast<int32_t>((static_cast<uint32_t>(c.dx()) << 16) | c.ax()); int16_t d = static_cast<int16_t>(v); c.set_ax(static_cast<uint16_t>(n / d)); c.set_dx(static_cast<uint16_t>(n % d)); }
                break;
            }
            case 0xF8: c.cf = false; break;
            case 0xF9: c.cf = true; break;
            case 0xFA: c.iflag = false; break;
            case 0xFB: c.iflag = true; break;
            case 0xFC: c.df = false; break;
            case 0xFD: c.df = true; break;
            case 0xFE: {
                auto m = dec_modrm();
                if (m.reg == 0) rm_w8(m, op_inc8(c, rm_r8(m)));
                else if (m.reg == 1) rm_w8(m, op_dec8(c, rm_r8(m)));
                break;
            }
            case 0xFF: {
                auto m = dec_modrm();
                if (m.reg == 0) rm_w16(m, op_inc16(c, rm_r16(m)));
                else if (m.reg == 1) rm_w16(m, op_dec16(c, rm_r16(m)));
                else if (m.reg == 2) call_near_indirect(rm_r16(m), c.ip);
                else if (m.reg == 3) { uint16_t tip = mem_r16(m.seg, m.ea), tcs = mem_r16(m.seg, static_cast<uint16_t>(m.ea + 2)); call_far_indirect(tcs, tip, c.cs, c.ip); }
                else if (m.reg == 4) { jump_dispatch(c.cs, rm_r16(m)); return false; }
                else if (m.reg == 5) { uint16_t tip = mem_r16(m.seg, m.ea), tcs = mem_r16(m.seg, static_cast<uint16_t>(m.ea + 2)); jump_dispatch(tcs, tip); return false; }
                else if (m.reg == 6) push16(rm_r16(m));
                break;
            }
            default: {
                char buf[160];
                std::snprintf(buf, sizeof(buf), "FALLBACK_UNSUPPORTED op=0x%02x at %04x:%04x",
                              op, c.cs, static_cast<unsigned>(c.ip - 1));
                log_msg(buf);
                c.halt_module = true;
                return false;
            }
        }
    }
    return !c.halt_module;
}

} // namespace orfd::recomp
