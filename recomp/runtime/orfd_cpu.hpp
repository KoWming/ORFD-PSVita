#pragma once
#include "orfd_vga.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>

namespace orfd::recomp {

// Clean-room 16-bit (with 386 32-bit operand support) real-mode execution state
// shared by statically recompiled native C++ modules and clean-room HAL services.
struct CpuState {
    // General-purpose 32-bit registers (16-bit AX..DI and 8-bit AL..BH overlay low bytes)
    uint32_t eax = 0, ecx = 0, edx = 0, ebx = 0;
    uint32_t esp = 0, ebp = 0, esi = 0, edi = 0;

    // Segment registers
    uint16_t es = 0, cs = 0, ss = 0, ds = 0, fs = 0, gs = 0;
    uint16_t ip = 0;

    // CPU flags (unpacked booleans allow GCC -O3 dead-store elimination!)
    bool cf = false;
    bool pf = false;
    bool af = false;
    bool zf = false;
    bool sf = false;
    bool tf = false;
    bool iflag = true;
    bool df = false;
    bool of = false;

    // Control flow status for lifted C++ functions
    bool halt_module = false;
    bool dispatch_redirect = false;
    uint16_t exit_code = 0;

    // Register accessors (16-bit & 8-bit)
    inline uint16_t ax() const { return static_cast<uint16_t>(eax); }
    inline uint16_t cx() const { return static_cast<uint16_t>(ecx); }
    inline uint16_t dx() const { return static_cast<uint16_t>(edx); }
    inline uint16_t bx() const { return static_cast<uint16_t>(ebx); }
    inline uint16_t sp() const { return static_cast<uint16_t>(esp); }
    inline uint16_t bp() const { return static_cast<uint16_t>(ebp); }
    inline uint16_t si() const { return static_cast<uint16_t>(esi); }
    inline uint16_t di() const { return static_cast<uint16_t>(edi); }

    inline void set_ax(uint16_t v) { eax = (eax & 0xFFFF0000u) | v; }
    inline void set_cx(uint16_t v) { ecx = (ecx & 0xFFFF0000u) | v; }
    inline void set_dx(uint16_t v) { edx = (edx & 0xFFFF0000u) | v; }
    inline void set_bx(uint16_t v) { ebx = (ebx & 0xFFFF0000u) | v; }
    inline void set_sp(uint16_t v) { esp = (esp & 0xFFFF0000u) | v; }
    inline void set_bp(uint16_t v) { ebp = (ebp & 0xFFFF0000u) | v; }
    inline void set_si(uint16_t v) { esi = (esi & 0xFFFF0000u) | v; }
    inline void set_di(uint16_t v) { edi = (edi & 0xFFFF0000u) | v; }

    inline uint8_t al() const { return static_cast<uint8_t>(eax & 0xFFu); }
    inline uint8_t ah() const { return static_cast<uint8_t>((eax >> 8) & 0xFFu); }
    inline uint8_t cl() const { return static_cast<uint8_t>(ecx & 0xFFu); }
    inline uint8_t ch() const { return static_cast<uint8_t>((ecx >> 8) & 0xFFu); }
    inline uint8_t dl() const { return static_cast<uint8_t>(edx & 0xFFu); }
    inline uint8_t dh() const { return static_cast<uint8_t>((edx >> 8) & 0xFFu); }
    inline uint8_t bl() const { return static_cast<uint8_t>(ebx & 0xFFu); }
    inline uint8_t bh() const { return static_cast<uint8_t>((ebx >> 8) & 0xFFu); }

    inline void set_al(uint8_t v) { eax = (eax & 0xFFFFFF00u) | v; }
    inline void set_ah(uint8_t v) { eax = (eax & 0xFFFF00FFu) | (static_cast<uint32_t>(v) << 8); }
    inline void set_cl(uint8_t v) { ecx = (ecx & 0xFFFFFF00u) | v; }
    inline void set_ch(uint8_t v) { ecx = (ecx & 0xFFFF00FFu) | (static_cast<uint32_t>(v) << 8); }
    inline void set_dl(uint8_t v) { edx = (edx & 0xFFFFFF00u) | v; }
    inline void set_dh(uint8_t v) { edx = (edx & 0xFFFF00FFu) | (static_cast<uint32_t>(v) << 8); }
    inline void set_bl(uint8_t v) { ebx = (ebx & 0xFFFFFF00u) | v; }
    inline void set_bh(uint8_t v) { ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(v) << 8); }

    inline uint16_t pack_flags() const {
        return static_cast<uint16_t>(
            0x0002u |
            (cf ? 0x0001u : 0u) |
            (pf ? 0x0004u : 0u) |
            (af ? 0x0010u : 0u) |
            (zf ? 0x0040u : 0u) |
            (sf ? 0x0080u : 0u) |
            (tf ? 0x0100u : 0u) |
            (iflag ? 0x0200u : 0u) |
            (df ? 0x0400u : 0u) |
            (of ? 0x0800u : 0u));
    }

    inline void unpack_flags(uint16_t f) {
        cf = (f & 0x0001u) != 0;
        pf = (f & 0x0004u) != 0;
        af = (f & 0x0010u) != 0;
        zf = (f & 0x0040u) != 0;
        sf = (f & 0x0080u) != 0;
        tf = (f & 0x0100u) != 0;
        iflag = (f & 0x0200u) != 0;
        df = (f & 0x0400u) != 0;
        of = (f & 0x0800u) != 0;
    }

    // Condition code predicates
    inline bool cond_o() const { return of; }
    inline bool cond_no() const { return !of; }
    inline bool cond_b() const { return cf; }
    inline bool cond_ae() const { return !cf; }
    inline bool cond_e() const { return zf; }
    inline bool cond_ne() const { return !zf; }
    inline bool cond_be() const { return cf || zf; }
    inline bool cond_a() const { return !cf && !zf; }
    inline bool cond_s() const { return sf; }
    inline bool cond_ns() const { return !sf; }
    inline bool cond_p() const { return pf; }
    inline bool cond_np() const { return !pf; }
    inline bool cond_l() const { return sf != of; }
    inline bool cond_ge() const { return sf == of; }
    inline bool cond_le() const { return zf || (sf != of); }
    inline bool cond_g() const { return !zf && (sf == of); }
};

inline bool parity8(uint8_t v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return (v & 1u) == 0;
}

// Arithmetic / logic / shift helpers (exact x86 flag semantics)
inline uint8_t op_add8(CpuState& c, uint8_t a, uint8_t b) {
    uint32_t r = static_cast<uint32_t>(a) + b;
    uint8_t res = static_cast<uint8_t>(r);
    c.cf = r > 0xFFu;
    c.of = ((~(a ^ b) & (a ^ res)) & 0x80u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x80u) != 0;
    c.pf = parity8(res);
    return res;
}
inline uint16_t op_add16(CpuState& c, uint16_t a, uint16_t b) {
    uint32_t r = static_cast<uint32_t>(a) + b;
    uint16_t res = static_cast<uint16_t>(r);
    c.cf = r > 0xFFFFu;
    c.of = ((~(a ^ b) & (a ^ res)) & 0x8000u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x8000u) != 0;
    c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}
inline uint32_t op_add32(CpuState& c, uint32_t a, uint32_t b) {
    uint64_t r = static_cast<uint64_t>(a) + b;
    uint32_t res = static_cast<uint32_t>(r);
    c.cf = r > 0xFFFFFFFFull;
    c.of = ((~(a ^ b) & (a ^ res)) & 0x80000000u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x80000000u) != 0;
    c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}

inline uint8_t op_adc8(CpuState& c, uint8_t a, uint8_t b) {
    uint32_t carry = c.cf ? 1u : 0u;
    uint32_t r = static_cast<uint32_t>(a) + b + carry;
    uint8_t res = static_cast<uint8_t>(r);
    c.cf = r > 0xFFu;
    c.of = ((~(a ^ b) & (a ^ res)) & 0x80u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x80u) != 0;
    c.pf = parity8(res);
    return res;
}
inline uint16_t op_adc16(CpuState& c, uint16_t a, uint16_t b) {
    uint32_t carry = c.cf ? 1u : 0u;
    uint32_t r = static_cast<uint32_t>(a) + b + carry;
    uint16_t res = static_cast<uint16_t>(r);
    c.cf = r > 0xFFFFu;
    c.of = ((~(a ^ b) & (a ^ res)) & 0x8000u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x8000u) != 0;
    c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}
inline uint32_t op_adc32(CpuState& c, uint32_t a, uint32_t b) {
    uint64_t carry = c.cf ? 1ull : 0ull;
    uint64_t r = static_cast<uint64_t>(a) + b + carry;
    uint32_t res = static_cast<uint32_t>(r);
    c.cf = r > 0xFFFFFFFFull;
    c.of = ((~(a ^ b) & (a ^ res)) & 0x80000000u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x80000000u) != 0;
    c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}

inline uint8_t op_sub8(CpuState& c, uint8_t a, uint8_t b) {
    uint32_t r = static_cast<uint32_t>(a) - b;
    uint8_t res = static_cast<uint8_t>(r);
    c.cf = a < b;
    c.of = (((a ^ b) & (a ^ res)) & 0x80u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x80u) != 0;
    c.pf = parity8(res);
    return res;
}
inline uint16_t op_sub16(CpuState& c, uint16_t a, uint16_t b) {
    uint32_t r = static_cast<uint32_t>(a) - b;
    uint16_t res = static_cast<uint16_t>(r);
    c.cf = a < b;
    c.of = (((a ^ b) & (a ^ res)) & 0x8000u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x8000u) != 0;
    c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}
inline uint32_t op_sub32(CpuState& c, uint32_t a, uint32_t b) {
    uint64_t r = static_cast<uint64_t>(a) - b;
    uint32_t res = static_cast<uint32_t>(r);
    c.cf = a < b;
    c.of = (((a ^ b) & (a ^ res)) & 0x80000000u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x80000000u) != 0;
    c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}

inline uint8_t op_sbb8(CpuState& c, uint8_t a, uint8_t b) {
    uint32_t borrow = c.cf ? 1u : 0u;
    uint32_t r = static_cast<uint32_t>(a) - b - borrow;
    uint8_t res = static_cast<uint8_t>(r);
    c.cf = static_cast<uint32_t>(a) < (static_cast<uint32_t>(b) + borrow);
    c.of = (((a ^ b) & (a ^ res)) & 0x80u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x80u) != 0;
    c.pf = parity8(res);
    return res;
}
inline uint16_t op_sbb16(CpuState& c, uint16_t a, uint16_t b) {
    uint32_t borrow = c.cf ? 1u : 0u;
    uint32_t r = static_cast<uint32_t>(a) - b - borrow;
    uint16_t res = static_cast<uint16_t>(r);
    c.cf = static_cast<uint32_t>(a) < (static_cast<uint32_t>(b) + borrow);
    c.of = (((a ^ b) & (a ^ res)) & 0x8000u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x8000u) != 0;
    c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}
inline uint32_t op_sbb32(CpuState& c, uint32_t a, uint32_t b) {
    uint64_t borrow = c.cf ? 1ull : 0ull;
    uint64_t r = static_cast<uint64_t>(a) - b - borrow;
    uint32_t res = static_cast<uint32_t>(r);
    c.cf = static_cast<uint64_t>(a) < (static_cast<uint64_t>(b) + borrow);
    c.of = (((a ^ b) & (a ^ res)) & 0x80000000u) != 0;
    c.af = (((a ^ b ^ res) & 0x10u) != 0);
    c.zf = res == 0;
    c.sf = (res & 0x80000000u) != 0;
    c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}

inline uint8_t op_inc8(CpuState& c, uint8_t a) {
    bool saved_cf = c.cf;
    uint8_t res = op_add8(c, a, 1);
    c.cf = saved_cf;
    return res;
}
inline uint16_t op_inc16(CpuState& c, uint16_t a) {
    bool saved_cf = c.cf;
    uint16_t res = op_add16(c, a, 1);
    c.cf = saved_cf;
    return res;
}
inline uint32_t op_inc32(CpuState& c, uint32_t a) {
    bool saved_cf = c.cf;
    uint32_t res = op_add32(c, a, 1);
    c.cf = saved_cf;
    return res;
}

inline uint8_t op_dec8(CpuState& c, uint8_t a) {
    bool saved_cf = c.cf;
    uint8_t res = op_sub8(c, a, 1);
    c.cf = saved_cf;
    return res;
}
inline uint16_t op_dec16(CpuState& c, uint16_t a) {
    bool saved_cf = c.cf;
    uint16_t res = op_sub16(c, a, 1);
    c.cf = saved_cf;
    return res;
}
inline uint32_t op_dec32(CpuState& c, uint32_t a) {
    bool saved_cf = c.cf;
    uint32_t res = op_sub32(c, a, 1);
    c.cf = saved_cf;
    return res;
}

inline uint8_t op_logic8(CpuState& c, uint8_t res) {
    c.cf = false; c.of = false; c.af = false;
    c.zf = res == 0; c.sf = (res & 0x80u) != 0; c.pf = parity8(res);
    return res;
}
inline uint16_t op_logic16(CpuState& c, uint16_t res) {
    c.cf = false; c.of = false; c.af = false;
    c.zf = res == 0; c.sf = (res & 0x8000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}
inline uint32_t op_logic32(CpuState& c, uint32_t res) {
    c.cf = false; c.of = false; c.af = false;
    c.zf = res == 0; c.sf = (res & 0x80000000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}

inline uint8_t op_shl8(CpuState& c, uint8_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    if (cnt > 8) { c.cf = false; c.of = false; c.zf = true; c.sf = false; c.pf = true; return 0; }
    c.cf = ((v >> (8 - cnt)) & 1u) != 0;
    uint8_t res = static_cast<uint8_t>(v << cnt);
    if (cnt == 1) c.of = (((res >> 7) & 1u) != (c.cf ? 1u : 0u));
    c.zf = res == 0; c.sf = (res & 0x80u) != 0; c.pf = parity8(res);
    return res;
}
inline uint16_t op_shl16(CpuState& c, uint16_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    if (cnt > 16) { c.cf = false; c.of = false; c.zf = true; c.sf = false; c.pf = true; return 0; }
    c.cf = ((v >> (16 - cnt)) & 1u) != 0;
    uint16_t res = static_cast<uint16_t>(v << cnt);
    if (cnt == 1) c.of = (((res >> 15) & 1u) != (c.cf ? 1u : 0u));
    c.zf = res == 0; c.sf = (res & 0x8000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}
inline uint32_t op_shl32(CpuState& c, uint32_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    c.cf = ((v >> (32 - cnt)) & 1u) != 0;
    uint32_t res = v << cnt;
    if (cnt == 1) c.of = (((res >> 31) & 1u) != (c.cf ? 1u : 0u));
    c.zf = res == 0; c.sf = (res & 0x80000000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}

inline uint8_t op_shr8(CpuState& c, uint8_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    if (cnt > 8) { c.cf = false; c.of = false; c.zf = true; c.sf = false; c.pf = true; return 0; }
    c.cf = ((v >> (cnt - 1)) & 1u) != 0;
    uint8_t res = static_cast<uint8_t>(v >> cnt);
    if (cnt == 1) c.of = (v & 0x80u) != 0;
    c.zf = res == 0; c.sf = (res & 0x80u) != 0; c.pf = parity8(res);
    return res;
}
inline uint16_t op_shr16(CpuState& c, uint16_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    if (cnt > 16) { c.cf = false; c.of = false; c.zf = true; c.sf = false; c.pf = true; return 0; }
    c.cf = ((v >> (cnt - 1)) & 1u) != 0;
    uint16_t res = static_cast<uint16_t>(v >> cnt);
    if (cnt == 1) c.of = (v & 0x8000u) != 0;
    c.zf = res == 0; c.sf = (res & 0x8000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}
inline uint32_t op_shr32(CpuState& c, uint32_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    c.cf = ((v >> (cnt - 1)) & 1u) != 0;
    uint32_t res = v >> cnt;
    if (cnt == 1) c.of = (v & 0x80000000u) != 0;
    c.zf = res == 0; c.sf = (res & 0x80000000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}

inline uint8_t op_sar8(CpuState& c, uint8_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    int8_t sv = static_cast<int8_t>(v);
    uint8_t res;
    if (cnt >= 8) {
        c.cf = sv < 0;
        res = sv < 0 ? 0xFFu : 0x00u;
    } else {
        c.cf = ((sv >> (cnt - 1)) & 1) != 0;
        res = static_cast<uint8_t>(sv >> cnt);
    }
    if (cnt == 1) c.of = false;
    c.zf = res == 0; c.sf = (res & 0x80u) != 0; c.pf = parity8(res);
    return res;
}
inline uint16_t op_sar16(CpuState& c, uint16_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    int16_t sv = static_cast<int16_t>(v);
    uint16_t res;
    if (cnt >= 16) {
        c.cf = sv < 0;
        res = sv < 0 ? 0xFFFFu : 0x0000u;
    } else {
        c.cf = ((sv >> (cnt - 1)) & 1) != 0;
        res = static_cast<uint16_t>(sv >> cnt);
    }
    if (cnt == 1) c.of = false;
    c.zf = res == 0; c.sf = (res & 0x8000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}
inline uint32_t op_sar32(CpuState& c, uint32_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    int32_t sv = static_cast<int32_t>(v);
    c.cf = ((sv >> (cnt - 1)) & 1) != 0;
    uint32_t res = static_cast<uint32_t>(sv >> cnt);
    if (cnt == 1) c.of = false;
    c.zf = res == 0; c.sf = (res & 0x80000000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    return res;
}

inline uint8_t op_rol8(CpuState& c, uint8_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    uint8_t r = cnt & 7u;
    uint8_t res = r ? static_cast<uint8_t>((v << r) | (v >> (8 - r))) : v;
    c.cf = (res & 1u) != 0;
    if (cnt == 1) c.of = (((res >> 7) & 1u) != (c.cf ? 1u : 0u));
    return res;
}
inline uint16_t op_rol16(CpuState& c, uint16_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    uint8_t r = cnt & 15u;
    uint16_t res = r ? static_cast<uint16_t>((v << r) | (v >> (16 - r))) : v;
    c.cf = (res & 1u) != 0;
    if (cnt == 1) c.of = (((res >> 15) & 1u) != (c.cf ? 1u : 0u));
    return res;
}
inline uint32_t op_rol32(CpuState& c, uint32_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    uint32_t res = (v << cnt) | (v >> (32 - cnt));
    c.cf = (res & 1u) != 0;
    if (cnt == 1) c.of = (((res >> 31) & 1u) != (c.cf ? 1u : 0u));
    return res;
}

inline uint8_t op_ror8(CpuState& c, uint8_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    uint8_t r = cnt & 7u;
    uint8_t res = r ? static_cast<uint8_t>((v >> r) | (v << (8 - r))) : v;
    c.cf = (res & 0x80u) != 0;
    if (cnt == 1) c.of = (((res >> 7) ^ (res >> 6)) & 1u) != 0;
    return res;
}
inline uint16_t op_ror16(CpuState& c, uint16_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    uint8_t r = cnt & 15u;
    uint16_t res = r ? static_cast<uint16_t>((v >> r) | (v << (16 - r))) : v;
    c.cf = (res & 0x8000u) != 0;
    if (cnt == 1) c.of = (((res >> 15) ^ (res >> 14)) & 1u) != 0;
    return res;
}
inline uint32_t op_ror32(CpuState& c, uint32_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    uint32_t res = (v >> cnt) | (v << (32 - cnt));
    c.cf = (res & 0x80000000u) != 0;
    if (cnt == 1) c.of = (((res >> 31) ^ (res >> 30)) & 1u) != 0;
    return res;
}

inline uint8_t op_rcl8(CpuState& c, uint8_t v, uint8_t cnt) {
    cnt = (cnt & 0x1Fu) % 9u;
    if (!cnt) return v;
    uint8_t res = v;
    for (uint8_t i = 0; i < cnt; ++i) {
        bool ncf = (res & 0x80u) != 0;
        res = static_cast<uint8_t>((res << 1) | (c.cf ? 1u : 0u));
        c.cf = ncf;
    }
    if (cnt == 1) c.of = (((res >> 7) & 1u) != (c.cf ? 1u : 0u));
    return res;
}
inline uint16_t op_rcl16(CpuState& c, uint16_t v, uint8_t cnt) {
    cnt = (cnt & 0x1Fu) % 17u;
    if (!cnt) return v;
    uint16_t res = v;
    for (uint8_t i = 0; i < cnt; ++i) {
        bool ncf = (res & 0x8000u) != 0;
        res = static_cast<uint16_t>((res << 1) | (c.cf ? 1u : 0u));
        c.cf = ncf;
    }
    if (cnt == 1) c.of = (((res >> 15) & 1u) != (c.cf ? 1u : 0u));
    return res;
}
inline uint32_t op_rcl32(CpuState& c, uint32_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    uint32_t res = v;
    for (uint8_t i = 0; i < cnt; ++i) {
        bool ncf = (res & 0x80000000u) != 0;
        res = (res << 1) | (c.cf ? 1u : 0u);
        c.cf = ncf;
    }
    if (cnt == 1) c.of = (((res >> 31) & 1u) != (c.cf ? 1u : 0u));
    return res;
}

inline uint8_t op_rcr8(CpuState& c, uint8_t v, uint8_t cnt) {
    cnt = (cnt & 0x1Fu) % 9u;
    if (!cnt) return v;
    uint8_t res = v;
    for (uint8_t i = 0; i < cnt; ++i) {
        bool ncf = (res & 1u) != 0;
        res = static_cast<uint8_t>((res >> 1) | (c.cf ? 0x80u : 0u));
        c.cf = ncf;
    }
    if (cnt == 1) c.of = (((res >> 7) ^ (res >> 6)) & 1u) != 0;
    return res;
}
inline uint16_t op_rcr16(CpuState& c, uint16_t v, uint8_t cnt) {
    cnt = (cnt & 0x1Fu) % 17u;
    if (!cnt) return v;
    uint16_t res = v;
    for (uint8_t i = 0; i < cnt; ++i) {
        bool ncf = (res & 1u) != 0;
        res = static_cast<uint16_t>((res >> 1) | (c.cf ? 0x8000u : 0u));
        c.cf = ncf;
    }
    if (cnt == 1) c.of = (((res >> 15) ^ (res >> 14)) & 1u) != 0;
    return res;
}
inline uint32_t op_rcr32(CpuState& c, uint32_t v, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return v;
    uint32_t res = v;
    for (uint8_t i = 0; i < cnt; ++i) {
        bool ncf = (res & 1u) != 0;
        res = (res >> 1) | (c.cf ? 0x80000000u : 0u);
        c.cf = ncf;
    }
    if (cnt == 1) c.of = (((res >> 31) ^ (res >> 30)) & 1u) != 0;
    return res;
}

inline uint16_t op_shld16(CpuState& c, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return dst;
    uint32_t comb = (static_cast<uint32_t>(dst) << 16) | src;
    c.cf = ((comb >> (32 - cnt)) & 1u) != 0;
    uint16_t res = static_cast<uint16_t>((comb << cnt) >> 16);
    c.zf = res == 0; c.sf = (res & 0x8000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    if (cnt == 1) c.of = (((res ^ dst) & 0x8000u) != 0);
    return res;
}
inline uint16_t op_shrd16(CpuState& c, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 0x1Fu;
    if (!cnt) return dst;
    uint32_t comb = (static_cast<uint32_t>(src) << 16) | dst;
    c.cf = ((comb >> (cnt - 1)) & 1u) != 0;
    uint16_t res = static_cast<uint16_t>(comb >> cnt);
    c.zf = res == 0; c.sf = (res & 0x8000u) != 0; c.pf = parity8(static_cast<uint8_t>(res));
    if (cnt == 1) c.of = (((res ^ dst) & 0x8000u) != 0);
    return res;
}

} // namespace orfd::recomp
