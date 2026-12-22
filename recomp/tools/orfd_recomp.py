#!/usr/bin/env python3
"""
Clean-room 16-bit x86 (8086/286/386 real-mode) MZ Static Recompiler for ORFD.

Reads a 16-bit DOS MZ binary, performs recursive-descent CFG discovery + switch-table
and far-pointer seed recovery, and emits portable C++17 native functions targeting
recomp/runtime/orfd_hal.hpp.

Generated output MUST be written into .work-data/recomp/gen/ (never into public source).
"""

import argparse
import os
import struct
import sys
from collections import deque

LOAD_SEG = 0x1000

REG8_GET = ["c.al()", "c.cl()", "c.dl()", "c.bl()", "c.ah()", "c.ch()", "c.dh()", "c.bh()"]
REG8_SET = ["c.set_al", "c.set_cl", "c.set_dl", "c.set_bl", "c.set_ah", "c.set_ch", "c.set_dh", "c.set_bh"]
REG16_GET = ["c.ax()", "c.cx()", "c.dx()", "c.bx()", "c.sp()", "c.bp()", "c.si()", "c.di()"]
REG16_SET = ["c.set_ax", "c.set_cx", "c.set_dx", "c.set_bx", "c.set_sp", "c.set_bp", "c.set_si", "c.set_di"]
REG32_NAME = ["c.eax", "c.ecx", "c.edx", "c.ebx", "c.esp", "c.ebp", "c.esi", "c.edi"]
SREG_NAME = ["c.es", "c.cs", "c.ss", "c.ds", "c.fs", "c.gs"]

COND_FN = [
    "c.cond_o()", "c.cond_no()", "c.cond_b()", "c.cond_ae()",
    "c.cond_e()", "c.cond_ne()", "c.cond_be()", "c.cond_a()",
    "c.cond_s()", "c.cond_ns()", "c.cond_p()", "c.cond_np()",
    "c.cond_l()", "c.cond_ge()", "c.cond_le()", "c.cond_g()",
]


def s8(v):
    return v - 256 if v >= 128 else v


def s16(v):
    return v - 65536 if v >= 32768 else v


def s32(v):
    return v - 0x100000000 if v >= 0x80000000 else v


class MzImage:
    def __init__(self, path):
        raw = open(path, "rb").read()
        if raw[:2] != b"MZ":
            raise ValueError(f"{path}: not an MZ executable")
        e_cblp, e_cp, e_crlc, e_cparhdr = struct.unpack_from("<4H", raw, 2)
        e_ss, e_sp, e_csum, e_ip, e_cs, e_lfarlc = struct.unpack_from("<6H", raw, 14)
        hdr_size = e_cparhdr * 16
        total_img = e_cp * 512
        if e_cblp != 0 and total_img >= 512:
            total_img -= (512 - e_cblp)
        total_img = min(total_img, len(raw))
        self.body = bytearray(raw[hdr_size:total_img])
        self.entry_cs = (LOAD_SEG + e_cs) & 0xFFFF
        self.entry_ip = e_ip

        # Extract DGROUP segment from Borland/TGL startup stub (sub ax, dgroup at offset 3)
        self.dgroup_rel = struct.unpack_from("<H", self.body, 4)[0]
        self.code_end = self.dgroup_rel * 16
        self.dgroup_seg = LOAD_SEG + self.dgroup_rel

        # Apply relocations and record every relocated segment slot
        self.relocs = []  # list of (body_off, relocated_val)
        for i in range(e_crlc):
            off, seg = struct.unpack_from("<HH", raw, e_lfarlc + i * 4)
            boff = seg * 16 + off
            if boff + 2 <= len(self.body):
                val = (struct.unpack_from("<H", self.body, boff)[0] + LOAD_SEG) & 0xFFFF
                struct.pack_into("<H", self.body, boff, val)
                self.relocs.append((boff, val))

    def lin_to_body(self, cs, ip):
        return ((cs - LOAD_SEG) << 4) + ip

    def valid_code(self, cs, ip):
        boff = self.lin_to_body(cs, ip)
        return 0 <= boff < self.code_end

    def u8(self, boff):
        return self.body[boff]

    def u16(self, boff):
        return struct.unpack_from("<H", self.body, boff)[0]

    def u32(self, boff):
        return struct.unpack_from("<I", self.body, boff)[0]


class Inst:
    __slots__ = ("cs", "ip", "next_ip", "length", "code", "targets", "call_targets",
                 "falls_through", "is_ret", "is_ind_jmp", "ind_jmp_info")

    def __init__(self, cs, ip):
        self.cs = cs
        self.ip = ip
        self.next_ip = ip
        self.length = 0
        self.code = ""
        self.targets = []       # (target_cs, target_ip) for jumps/branches
        self.call_targets = []  # (target_cs, target_ip) for calls
        self.falls_through = True
        self.is_ret = False
        self.is_ind_jmp = False
        self.ind_jmp_info = None


class Decoder:
    def __init__(self, img: MzImage):
        self.img = img

    def decode_one(self, cs, ip):
        """Decode one 16-bit x86 instruction at (cs, ip) and emit C++ statement(s)."""
        img = self.img
        boff0 = img.lin_to_body(cs, ip)
        if boff0 < 0 or boff0 >= img.code_end:
            return None
        pos = boff0

        def r8():
            nonlocal pos
            v = img.body[pos]
            pos += 1
            return v

        def r16():
            nonlocal pos
            v = struct.unpack_from("<H", img.body, pos)[0]
            pos += 2
            return v

        def r32():
            nonlocal pos
            v = struct.unpack_from("<I", img.body, pos)[0]
            pos += 4
            return v

        seg_ovr = None
        op32 = False
        addr32 = False
        rep = None  # "rep", "repne"

        # Consume prefixes
        while pos < img.code_end:
            b = img.body[pos]
            if b == 0x26: seg_ovr = "c.es"; pos += 1
            elif b == 0x2E: seg_ovr = "c.cs"; pos += 1
            elif b == 0x36: seg_ovr = "c.ss"; pos += 1
            elif b == 0x3E: seg_ovr = "c.ds"; pos += 1
            elif b == 0x64: seg_ovr = "c.fs"; pos += 1
            elif b == 0x65: seg_ovr = "c.gs"; pos += 1
            elif b == 0x66: op32 = True; pos += 1
            elif b == 0x67: addr32 = True; pos += 1
            elif b == 0xF0: pos += 1  # LOCK
            elif b == 0xF2: rep = "repne"; pos += 1
            elif b == 0xF3: rep = "rep"; pos += 1
            else: break

        if pos >= img.code_end:
            return None

        op = r8()
        inst = Inst(cs, ip)

        def decode_modrm():
            modrm = r8()
            mod = (modrm >> 6) & 3
            reg = (modrm >> 3) & 7
            rm = modrm & 7
            if mod == 3:
                return mod, reg, rm, None, None, None
            # 16-bit addressing mode (addr32 not used in 16-bit DOS, handle standard 16-bit)
            def_seg = "c.ds"
            disp_val = 0
            if mod == 0 and rm == 6:
                disp = r16()
                disp_val = disp
                ea = f"uint16_t(0x{disp:04x}u)"
            else:
                if rm == 0: base = "(c.bx() + c.si())"
                elif rm == 1: base = "(c.bx() + c.di())"
                elif rm == 2: base = "(c.bp() + c.si())"; def_seg = "c.ss"
                elif rm == 3: base = "(c.bp() + c.di())"; def_seg = "c.ss"
                elif rm == 4: base = "c.si()"
                elif rm == 5: base = "c.di()"
                elif rm == 6: base = "c.bp()"; def_seg = "c.ss"
                else: base = "c.bx()"
                if mod == 0:
                    ea = f"uint16_t({base})"
                elif mod == 1:
                    d = s8(r8())
                    disp_val = d & 0xFFFF
                    ea = f"uint16_t({base} + {d})"
                else:
                    d = r16()
                    disp_val = d
                    ea = f"uint16_t({base} + 0x{d:04x}u)"
            seg = seg_ovr if seg_ovr else def_seg
            return mod, reg, rm, seg, ea, disp_val

        def rm_read(mod, rm, seg, ea, bits):
            if mod == 3:
                if bits == 8: return REG8_GET[rm]
                if bits == 16: return REG16_GET[rm]
                return REG32_NAME[rm]
            if bits == 8: return f"m.mem_r8({seg}, {ea})"
            if bits == 16: return f"m.mem_r16({seg}, {ea})"
            return f"m.mem_r32({seg}, {ea})"

        def rm_write(mod, rm, seg, ea, bits, val_expr):
            if mod == 3:
                if bits == 8: return f"{REG8_SET[rm]}({val_expr});"
                if bits == 16: return f"{REG16_SET[rm]}({val_expr});"
                return f"{REG32_NAME[rm]} = ({val_expr});"
            if bits == 8: return f"m.mem_w8({seg}, {ea}, {val_expr});"
            if bits == 16: return f"m.mem_w16({seg}, {ea}, {val_expr});"
            return f"m.mem_w32({seg}, {ea}, {val_expr});"

        def reg_get(r, bits):
            if bits == 8: return REG8_GET[r]
            if bits == 16: return REG16_GET[r]
            return REG32_NAME[r]

        def reg_set(r, bits, val_expr):
            if bits == 8: return f"{REG8_SET[r]}({val_expr});"
            if bits == 16: return f"{REG16_SET[r]}({val_expr});"
            return f"{REG32_NAME[r]} = ({val_expr});"

        def alu_expr(alu_op, bits, a, b):
            if alu_op == 0: return f"op_add{bits}(c, {a}, {b})", True
            if alu_op == 1: return f"op_logic{bits}(c, ({a}) | ({b}))", True
            if alu_op == 2: return f"op_adc{bits}(c, {a}, {b})", True
            if alu_op == 3: return f"op_sbb{bits}(c, {a}, {b})", True
            if alu_op == 4: return f"op_logic{bits}(c, ({a}) & ({b}))", True
            if alu_op == 5: return f"op_sub{bits}(c, {a}, {b})", True
            if alu_op == 6: return f"op_logic{bits}(c, ({a}) ^ ({b}))", True
            return f"op_sub{bits}(c, {a}, {b})", False  # CMP

        def shift_expr(sop, bits, val, cnt):
            names = ["rol", "ror", "rcl", "rcr", "shl", "shr", "shl", "sar"]
            return f"op_{names[sop]}{bits}(c, {val}, {cnt})"

        wbits = 32 if op32 else 16
        wtype = "uint32_t" if op32 else "uint16_t"
        st_seg = seg_ovr if seg_ovr else "c.ds"
        stmt = None

        # --- 1. ALU 0x00..0x3D ---
        if op < 0x40 and (op & 7) < 6:
            alu_op = (op >> 3) & 7
            sub = op & 7
            bits = 8 if (sub in (0, 2, 4)) else wbits
            ut = f"uint{bits}_t"
            if sub in (0, 1):  # ALU r/m, r
                mod, reg, rm, seg, ea, _ = decode_modrm()
                if mod == 3:
                    expr, store = alu_expr(alu_op, bits, rm_read(mod, rm, seg, ea, bits), reg_get(reg, bits))
                    stmt = rm_write(mod, rm, seg, ea, bits, expr) if store else f"(void){expr};"
                else:
                    expr, store = alu_expr(alu_op, bits, f"m.mem_r{bits}(_s, _ea)", reg_get(reg, bits))
                    if store:
                        stmt = f"{{ uint16_t _s={seg}, _ea={ea}; {ut} _v={expr}; m.mem_w{bits}(_s, _ea, _v); }}"
                    else:
                        stmt = f"{{ uint16_t _s={seg}, _ea={ea}; (void){expr}; }}"
            elif sub in (2, 3):  # ALU r, r/m
                mod, reg, rm, seg, ea, _ = decode_modrm()
                expr, store = alu_expr(alu_op, bits, reg_get(reg, bits), rm_read(mod, rm, seg, ea, bits))
                stmt = reg_set(reg, bits, expr) if store else f"(void){expr};"
            else:  # ALU AL/AX/EAX, imm
                imm = r8() if bits == 8 else (r32() if bits == 32 else r16())
                expr, store = alu_expr(alu_op, bits, reg_get(0, bits), f"0x{imm:x}u")
                stmt = reg_set(0, bits, expr) if store else f"(void){expr};"

        # --- 2. Push/Pop seg regs ---
        elif op == 0x06: stmt = "m.push16(c.es);"
        elif op == 0x07: stmt = "c.es = m.pop16();"
        elif op == 0x0E: stmt = "m.push16(c.cs);"
        elif op == 0x16: stmt = "m.push16(c.ss);"
        elif op == 0x17: stmt = "c.ss = m.pop16();"
        elif op == 0x1E: stmt = "m.push16(c.ds);"
        elif op == 0x1F: stmt = "c.ds = m.pop16();"

        # --- 3. BCD / ASCII adjust ---
        elif op == 0x27:  # DAA
            stmt = "{ uint8_t al=c.al(); bool ocf=c.cf; c.cf=false; if((al&0xF)>9||c.af){ uint16_t t=al+6; al=uint8_t(t); c.cf=ocf||(t>0xFF); c.af=true; } else c.af=false; if(al>0x99||ocf){ al=uint8_t(al+0x60); c.cf=true; } c.set_al(al); c.zf=(al==0); c.sf=(al&0x80)!=0; c.pf=parity8(al); }"
        elif op == 0x2F:  # DAS
            stmt = "{ uint8_t al=c.al(); bool ocf=c.cf; c.cf=false; if((al&0xF)>9||c.af){ int t=int(al)-6; al=uint8_t(t); c.cf=ocf||(t<0); c.af=true; } else c.af=false; if(al>0x99||ocf){ al=uint8_t(al-0x60); c.cf=true; } c.set_al(al); c.zf=(al==0); c.sf=(al&0x80)!=0; c.pf=parity8(al); }"
        elif op == 0x37:  # AAA
            stmt = "{ if((c.al()&0xF)>9||c.af){ c.set_ax(uint16_t(c.ax()+0x106)); c.af=c.cf=true; } else { c.af=c.cf=false; } c.set_al(c.al()&0xF); }"
        elif op == 0x3F:  # AAS
            stmt = "{ if((c.al()&0xF)>9||c.af){ c.set_ax(uint16_t(c.ax()-0x106)); c.af=c.cf=true; } else { c.af=c.cf=false; } c.set_al(c.al()&0xF); }"

        # --- 4. INC / DEC / PUSH / POP reg ---
        elif 0x40 <= op <= 0x47:
            r = op - 0x40
            stmt = reg_set(r, wbits, f"op_inc{wbits}(c, {reg_get(r, wbits)})")
        elif 0x48 <= op <= 0x4F:
            r = op - 0x48
            stmt = reg_set(r, wbits, f"op_dec{wbits}(c, {reg_get(r, wbits)})")
        elif 0x50 <= op <= 0x57:
            r = op - 0x50
            stmt = f"m.push{wbits}({reg_get(r, wbits)});"
        elif 0x58 <= op <= 0x5F:
            r = op - 0x58
            stmt = reg_set(r, wbits, f"m.pop{wbits}()")

        # --- 5. PUSHA / POPA / PUSH imm / IMUL imm ---
        elif op == 0x60:
            if op32:
                stmt = "{ uint32_t _sp=c.esp; m.push32(c.eax); m.push32(c.ecx); m.push32(c.edx); m.push32(c.ebx); m.push32(_sp); m.push32(c.ebp); m.push32(c.esi); m.push32(c.edi); }"
            else:
                stmt = "{ uint16_t _sp=c.sp(); m.push16(c.ax()); m.push16(c.cx()); m.push16(c.dx()); m.push16(c.bx()); m.push16(_sp); m.push16(c.bp()); m.push16(c.si()); m.push16(c.di()); }"
        elif op == 0x61:
            if op32:
                stmt = "{ c.edi=m.pop32(); c.esi=m.pop32(); c.ebp=m.pop32(); (void)m.pop32(); c.ebx=m.pop32(); c.edx=m.pop32(); c.ecx=m.pop32(); c.eax=m.pop32(); }"
            else:
                stmt = "{ c.set_di(m.pop16()); c.set_si(m.pop16()); c.set_bp(m.pop16()); (void)m.pop16(); c.set_bx(m.pop16()); c.set_dx(m.pop16()); c.set_cx(m.pop16()); c.set_ax(m.pop16()); }"
        elif op == 0x68:
            imm = r32() if op32 else r16()
            stmt = f"m.push{wbits}(0x{imm:x}u);"
        elif op == 0x6A:
            imm = s8(r8()) & (0xFFFFFFFF if op32 else 0xFFFF)
            stmt = f"m.push{wbits}(0x{imm:x}u);"
        elif op in (0x69, 0x6B):  # IMUL r, r/m, imm
            mod, reg, rm, seg, ea, _ = decode_modrm()
            imm = s8(r8()) if op == 0x6B else (s32(r32()) if op32 else s16(r16()))
            src = rm_read(mod, rm, seg, ea, wbits)
            if op32:
                stmt = f"{{ int64_t _r=int64_t(int32_t({src})) * int64_t({imm}); c.cf=c.of=(_r!=int64_t(int32_t(_r))); {reg_set(reg, 32, 'uint32_t(_r)')} }}"
            else:
                stmt = f"{{ int32_t _r=int32_t(int16_t({src})) * int32_t({imm}); c.cf=c.of=(_r!=int32_t(int16_t(_r))); {reg_set(reg, 16, 'uint16_t(_r)')} }}"

        # --- 6. Conditional Jumps Jcc rel8 (0x70..0x7F) ---
        elif 0x70 <= op <= 0x7F:
            rel = s8(r8())
            next_ip = (ip + (pos - boff0)) & 0xFFFF
            tgt = (next_ip + rel) & 0xFFFF
            inst.targets.append((cs, tgt))
            y = f"m.poll_yield_at(0x{cs:04x}u, 0x{tgt:04x}u);" if rel < 0 else ""
            stmt = f"if ({COND_FN[op - 0x70]}) {{ {y} goto L_{tgt:04x}; }}"

        # --- 7. ALU Group 1 (0x80..0x83) ---
        elif op in (0x80, 0x81, 0x82, 0x83):
            mod, alu_op, rm, seg, ea, _ = decode_modrm()
            bits = 8 if op in (0x80, 0x82) else wbits
            if op in (0x80, 0x82):
                imm = r8()
            elif op == 0x83:
                imm = s8(r8()) & (0xFFFFFFFF if bits == 32 else 0xFFFF)
            else:
                imm = r32() if bits == 32 else r16()
            ut = f"uint{bits}_t"
            if mod == 3:
                expr, store = alu_expr(alu_op, bits, rm_read(mod, rm, seg, ea, bits), f"0x{imm:x}u")
                stmt = rm_write(mod, rm, seg, ea, bits, expr) if store else f"(void){expr};"
            else:
                expr, store = alu_expr(alu_op, bits, f"m.mem_r{bits}(_s, _ea)", f"0x{imm:x}u")
                if store:
                    stmt = f"{{ uint16_t _s={seg}, _ea={ea}; {ut} _v={expr}; m.mem_w{bits}(_s, _ea, _v); }}"
                else:
                    stmt = f"{{ uint16_t _s={seg}, _ea={ea}; (void){expr}; }}"

        # --- 8. TEST / XCHG / MOV / LEA / POP rm ---
        elif op in (0x84, 0x85):
            bits = 8 if op == 0x84 else wbits
            mod, reg, rm, seg, ea, _ = decode_modrm()
            stmt = f"(void)op_logic{bits}(c, ({rm_read(mod, rm, seg, ea, bits)}) & ({reg_get(reg, bits)}));"
        elif op in (0x86, 0x87):
            bits = 8 if op == 0x86 else wbits
            mod, reg, rm, seg, ea, _ = decode_modrm()
            ut = f"uint{bits}_t"
            if mod == 3:
                stmt = f"{{ {ut} _t={reg_get(reg, bits)}; {reg_set(reg, bits, rm_read(mod, rm, seg, ea, bits))} {rm_write(mod, rm, seg, ea, bits, '_t')} }}"
            else:
                stmt = f"{{ uint16_t _s={seg}, _ea={ea}; {ut} _t=m.mem_r{bits}(_s, _ea); m.mem_w{bits}(_s, _ea, {reg_get(reg, bits)}); {reg_set(reg, bits, '_t')} }}"
        elif op in (0x88, 0x89):
            bits = 8 if op == 0x88 else wbits
            mod, reg, rm, seg, ea, _ = decode_modrm()
            stmt = rm_write(mod, rm, seg, ea, bits, reg_get(reg, bits))
        elif op in (0x8A, 0x8B):
            bits = 8 if op == 0x8A else wbits
            mod, reg, rm, seg, ea, _ = decode_modrm()
            stmt = reg_set(reg, bits, rm_read(mod, rm, seg, ea, bits))
        elif op == 0x8C:  # MOV r/m16, Sreg
            mod, reg, rm, seg, ea, _ = decode_modrm()
            stmt = rm_write(mod, rm, seg, ea, 16, SREG_NAME[reg & 7])
        elif op == 0x8D:  # LEA r, m
            mod, reg, rm, seg, ea, _ = decode_modrm()
            if mod == 3: return None
            stmt = reg_set(reg, wbits, ea)
        elif op == 0x8E:  # MOV Sreg, r/m16
            mod, reg, rm, seg, ea, _ = decode_modrm()
            stmt = f"{SREG_NAME[reg & 7]} = {rm_read(mod, rm, seg, ea, 16)};"
        elif op == 0x8F:  # POP r/m
            mod, reg, rm, seg, ea, _ = decode_modrm()
            stmt = f"{{ {wtype} _v=m.pop{wbits}(); {rm_write(mod, rm, seg, ea, wbits, '_v')} }}"

        # --- 9. NOP / XCHG AX, r / CBW / CWD / CALL far / WAIT / PUSHF / POPF / SAHF / LAHF ---
        elif op == 0x90: stmt = "/* nop */"
        elif 0x91 <= op <= 0x97:
            r = op - 0x90
            stmt = f"{{ {wtype} _t={reg_get(0, wbits)}; {reg_set(0, wbits, reg_get(r, wbits))} {reg_set(r, wbits, '_t')} }}"
        elif op == 0x98:
            stmt = "c.eax = uint32_t(int32_t(int16_t(c.ax())));" if op32 else "c.set_ax(uint16_t(int16_t(int8_t(c.al()))));"
        elif op == 0x99:
            stmt = "c.edx = (c.eax & 0x80000000u) ? 0xFFFFFFFFu : 0u;" if op32 else "c.set_dx((c.ax() & 0x8000u) ? 0xFFFFu : 0u);"
        elif op == 0x9A:  # CALL ptr16:16
            tip = r16()
            tcs = r16()
            next_ip = (ip + (pos - boff0)) & 0xFFFF
            inst.call_targets.append((tcs, tip))
            stmt = f"{{ m.push16(0x{cs:04x}u); m.push16(0x{next_ip:04x}u); if (!run_call(m, 0x{tcs:04x}u, 0x{tip:04x}u, 0x{cs:04x}u, 0x{next_ip:04x}u)) return false; }}"
        elif op == 0x9B: stmt = "/* wait */"
        elif op == 0x9C: stmt = "m.push16(c.pack_flags());" if not op32 else "m.push32(c.pack_flags());"
        elif op == 0x9D: stmt = "c.unpack_flags(m.pop16());" if not op32 else "c.unpack_flags(uint16_t(m.pop32()));"
        elif op == 0x9E: stmt = "c.unpack_flags(uint16_t((c.pack_flags() & 0xFF00u) | c.ah()));"
        elif op == 0x9F: stmt = "c.set_ah(uint8_t(c.pack_flags() & 0xFFu));"

        # --- 10. MOV moffs / String ops / TEST imm / MOV reg, imm ---
        elif op == 0xA0:
            off = r16()
            stmt = f"c.set_al(m.mem_r8({st_seg}, 0x{off:04x}u));"
        elif op == 0xA1:
            off = r16()
            stmt = reg_set(0, wbits, f"m.mem_r{wbits}({st_seg}, 0x{off:04x}u)")
        elif op == 0xA2:
            off = r16()
            stmt = f"m.mem_w8({st_seg}, 0x{off:04x}u, c.al());"
        elif op == 0xA3:
            off = r16()
            stmt = f"m.mem_w{wbits}({st_seg}, 0x{off:04x}u, {reg_get(0, wbits)});"
        elif op in (0xA4, 0xA5):  # MOVSB/W/D
            bits = 8 if op == 0xA4 else wbits
            step = bits // 8
            if rep and bits == 8:
                stmt = f"m.rep_movsb({st_seg});"
            elif rep and bits == 16:
                stmt = f"m.rep_movsw({st_seg});"
            else:
                body_s = f"m.mem_w{bits}(c.es, c.di(), m.mem_r{bits}({st_seg}, c.si())); c.set_si(uint16_t(c.si() + (c.df ? -{step} : {step}))); c.set_di(uint16_t(c.di() + (c.df ? -{step} : {step})));"
                stmt = f"while (c.cx()) {{ {body_s} c.set_cx(uint16_t(c.cx() - 1)); }}" if rep else f"{{ {body_s} }}"
        elif op in (0xA6, 0xA7):  # CMPSB/W/D
            bits = 8 if op == 0xA6 else wbits
            step = bits // 8
            body_s = f"(void)op_sub{bits}(c, m.mem_r{bits}({st_seg}, c.si()), m.mem_r{bits}(c.es, c.di())); c.set_si(uint16_t(c.si() + (c.df ? -{step} : {step}))); c.set_di(uint16_t(c.di() + (c.df ? -{step} : {step})));"
            if rep == "rep":
                stmt = f"while (c.cx()) {{ {body_s} c.set_cx(uint16_t(c.cx() - 1)); if (!c.zf) break; }}"
            elif rep == "repne":
                stmt = f"while (c.cx()) {{ {body_s} c.set_cx(uint16_t(c.cx() - 1)); if (c.zf) break; }}"
            else:
                stmt = f"{{ {body_s} }}"
        elif op == 0xA8:
            imm = r8()
            stmt = f"(void)op_logic8(c, c.al() & 0x{imm:02x}u);"
        elif op == 0xA9:
            imm = r32() if op32 else r16()
            stmt = f"(void)op_logic{wbits}(c, {reg_get(0, wbits)} & 0x{imm:x}u);"
        elif op in (0xAA, 0xAB):  # STOSB/W/D
            bits = 8 if op == 0xAA else wbits
            step = bits // 8
            if rep and bits == 8:
                stmt = "m.rep_stosb();"
            elif rep and bits == 16:
                stmt = "m.rep_stosw();"
            else:
                body_s = f"m.mem_w{bits}(c.es, c.di(), {reg_get(0, bits)}); c.set_di(uint16_t(c.di() + (c.df ? -{step} : {step})));"
                stmt = f"while (c.cx()) {{ {body_s} c.set_cx(uint16_t(c.cx() - 1)); }}" if rep else f"{{ {body_s} }}"
        elif op in (0xAC, 0xAD):  # LODSB/W/D
            bits = 8 if op == 0xAC else wbits
            step = bits // 8
            body_s = f"{reg_set(0, bits, f'm.mem_r{bits}({st_seg}, c.si())')} c.set_si(uint16_t(c.si() + (c.df ? -{step} : {step})));"
            stmt = f"while (c.cx()) {{ {body_s} c.set_cx(uint16_t(c.cx() - 1)); }}" if rep else f"{{ {body_s} }}"
        elif op in (0xAE, 0xAF):  # SCASB/W/D
            bits = 8 if op == 0xAE else wbits
            step = bits // 8
            body_s = f"(void)op_sub{bits}(c, {reg_get(0, bits)}, m.mem_r{bits}(c.es, c.di())); c.set_di(uint16_t(c.di() + (c.df ? -{step} : {step})));"
            if rep == "rep":
                stmt = f"while (c.cx()) {{ {body_s} c.set_cx(uint16_t(c.cx() - 1)); if (!c.zf) break; }}"
            elif rep == "repne":
                stmt = f"while (c.cx()) {{ {body_s} c.set_cx(uint16_t(c.cx() - 1)); if (c.zf) break; }}"
            else:
                stmt = f"{{ {body_s} }}"
        elif 0xB0 <= op <= 0xB7:
            imm = r8()
            stmt = reg_set(op - 0xB0, 8, f"0x{imm:02x}u")
        elif 0xB8 <= op <= 0xBF:
            imm = r32() if op32 else r16()
            stmt = reg_set(op - 0xB8, wbits, f"0x{imm:x}u")

        # --- 11. Shifts C0/C1/D0/D1/D2/D3 ---
        elif op in (0xC0, 0xC1, 0xD0, 0xD1, 0xD2, 0xD3):
            bits = 8 if op in (0xC0, 0xD0, 0xD2) else wbits
            mod, sop, rm, seg, ea, _ = decode_modrm()
            if op in (0xC0, 0xC1): cnt = f"0x{r8():02x}u"
            elif op in (0xD0, 0xD1): cnt = "1u"
            else: cnt = "c.cl()"
            ut = f"uint{bits}_t"
            if mod == 3:
                stmt = rm_write(mod, rm, seg, ea, bits, shift_expr(sop, bits, rm_read(mod, rm, seg, ea, bits), cnt))
            else:
                stmt = f"{{ uint16_t _s={seg}, _ea={ea}; {ut} _v={shift_expr(sop, bits, f'm.mem_r{bits}(_s, _ea)', cnt)}; m.mem_w{bits}(_s, _ea, _v); }}"

        # --- 12. RET / LES / LDS / MOV imm / ENTER / LEAVE / RETF / INT / IRET ---
        elif op == 0xC2:
            imm = r16()
            inst.falls_through = False
            inst.is_ret = True
            stmt = f"{{ uint16_t _rip=m.pop16(); c.set_sp(uint16_t(c.sp() + 0x{imm:04x}u)); c.ip=_rip; return true; }}"
        elif op == 0xC3:
            inst.falls_through = False
            inst.is_ret = True
            stmt = "{ c.ip = m.pop16(); return true; }"
        elif op == 0xC4:  # LES r, m16:16
            mod, reg, rm, seg, ea, _ = decode_modrm()
            if mod == 3: return None
            stmt = f"{{ uint16_t _s={seg}, _ea={ea}; {reg_set(reg, 16, 'm.mem_r16(_s, _ea)')} c.es=m.mem_r16(_s, uint16_t(_ea+2)); }}"
        elif op == 0xC5:  # LDS r, m16:16
            mod, reg, rm, seg, ea, _ = decode_modrm()
            if mod == 3: return None
            stmt = f"{{ uint16_t _s={seg}, _ea={ea}; {reg_set(reg, 16, 'm.mem_r16(_s, _ea)')} c.ds=m.mem_r16(_s, uint16_t(_ea+2)); }}"
        elif op in (0xC6, 0xC7):
            bits = 8 if op == 0xC6 else wbits
            mod, reg, rm, seg, ea, _ = decode_modrm()
            imm = r8() if bits == 8 else (r32() if bits == 32 else r16())
            stmt = rm_write(mod, rm, seg, ea, bits, f"0x{imm:x}u")
        elif op == 0xC8:  # ENTER imm16, imm8
            alloc = r16()
            level = r8() & 0x1F
            if level == 0:
                stmt = f"{{ m.push16(c.bp()); c.set_bp(c.sp()); c.set_sp(uint16_t(c.sp() - 0x{alloc:04x}u)); }}"
            else:
                stmt = f"{{ m.push16(c.bp()); uint16_t _ft=c.sp(); for(int _i=1;_i<{level};++_i){{ c.set_bp(uint16_t(c.bp()-2)); m.push16(m.mem_r16(c.ss,c.bp())); }} m.push16(_ft); c.set_bp(_ft); c.set_sp(uint16_t(c.sp() - 0x{alloc:04x}u)); }}"
        elif op == 0xC9:  # LEAVE
            stmt = "{ c.set_sp(c.bp()); c.set_bp(m.pop16()); }"
        elif op == 0xCA:  # RETF imm16
            imm = r16()
            inst.falls_through = False
            inst.is_ret = True
            stmt = f"{{ uint16_t _rip=m.pop16(), _rcs=m.pop16(); c.set_sp(uint16_t(c.sp() + 0x{imm:04x}u)); c.cs=_rcs; c.ip=_rip; return true; }}"
        elif op == 0xCB:  # RETF
            inst.falls_through = False
            inst.is_ret = True
            stmt = "{ uint16_t _rip=m.pop16(), _rcs=m.pop16(); c.cs=_rcs; c.ip=_rip; return true; }"
        elif op == 0xCC:
            stmt = "m.handle_int(3);"
        elif op == 0xCD:
            vec = r8()
            stmt = f"m.handle_int(0x{vec:02x}u); if (c.halt_module) return false;"
        elif op == 0xCF:  # IRET
            inst.falls_through = False
            inst.is_ret = True
            stmt = "{ uint16_t _rip=m.pop16(), _rcs=m.pop16(), _rf=m.pop16(); c.unpack_flags(_rf); c.cs=_rcs; c.ip=_rip; return true; }"
        elif op == 0xD4:  # AAM
            base = r8()
            stmt = f"{{ uint8_t _b=0x{base:02x}u; if(_b){{ c.set_ah(c.al()/_b); c.set_al(c.al()%_b); }} c.zf=(c.al()==0); c.sf=(c.al()&0x80)!=0; c.pf=parity8(c.al()); }}"
        elif op == 0xD5:  # AAD
            base = r8()
            stmt = f"{{ uint8_t _al=uint8_t(c.al() + c.ah()*0x{base:02x}u); c.set_al(_al); c.set_ah(0); c.zf=(_al==0); c.sf=(_al&0x80)!=0; c.pf=parity8(_al); }}"
        elif op == 0xD7:  # XLAT
            stmt = f"c.set_al(m.mem_r8({st_seg}, uint16_t(c.bx() + c.al())));"

        # --- 13. LOOP / JCXZ / IN / OUT / CALL rel / JMP ---
        elif op in (0xE0, 0xE1, 0xE2):
            rel = s8(r8())
            next_ip = (ip + (pos - boff0)) & 0xFFFF
            tgt = (next_ip + rel) & 0xFFFF
            inst.targets.append((cs, tgt))
            cond = "c.cx() != 0" if op == 0xE2 else ("c.cx() != 0 && c.zf" if op == 0xE1 else "c.cx() != 0 && !c.zf")
            y = f"m.poll_yield_at(0x{cs:04x}u, 0x{tgt:04x}u);" if rel < 0 else ""
            stmt = f"{{ c.set_cx(uint16_t(c.cx() - 1)); if ({cond}) {{ {y} goto L_{tgt:04x}; }} }}"
        elif op == 0xE3:  # JCXZ
            rel = s8(r8())
            next_ip = (ip + (pos - boff0)) & 0xFFFF
            tgt = (next_ip + rel) & 0xFFFF
            inst.targets.append((cs, tgt))
            stmt = f"if (c.cx() == 0) goto L_{tgt:04x};"
        elif op == 0xE4: stmt = f"c.set_al(m.io_in8(0x{r8():02x}u));"
        elif op == 0xE5: stmt = f"c.set_ax(m.io_in16(0x{r8():02x}u));"
        elif op == 0xE6: stmt = f"m.io_out8(0x{r8():02x}u, c.al());"
        elif op == 0xE7: stmt = f"m.io_out16(0x{r8():02x}u, c.ax());"
        elif op == 0xE8:  # CALL rel16
            rel = s16(r16())
            next_ip = (ip + (pos - boff0)) & 0xFFFF
            tgt = (next_ip + rel) & 0xFFFF
            inst.call_targets.append((cs, tgt))
            stmt = f"{{ m.push16(0x{next_ip:04x}u); if (!run_call(m, 0x{cs:04x}u, 0x{tgt:04x}u, 0x{cs:04x}u, 0x{next_ip:04x}u)) return false; }}"
        elif op == 0xE9:  # JMP rel16
            rel = s16(r16())
            next_ip = (ip + (pos - boff0)) & 0xFFFF
            tgt = (next_ip + rel) & 0xFFFF
            inst.targets.append((cs, tgt))
            inst.falls_through = False
            y = f"m.poll_yield_at(0x{cs:04x}u, 0x{tgt:04x}u);" if rel < 0 else ""
            stmt = f"{{ {y} goto L_{tgt:04x}; }}"
        elif op == 0xEA:  # JMP ptr16:16
            tip = r16()
            tcs = r16()
            inst.targets.append((tcs, tip))
            inst.falls_through = False
            stmt = f"{{ m.jump_dispatch(0x{tcs:04x}u, 0x{tip:04x}u); return false; }}"
        elif op == 0xEB:  # JMP rel8
            rel = s8(r8())
            next_ip = (ip + (pos - boff0)) & 0xFFFF
            tgt = (next_ip + rel) & 0xFFFF
            inst.targets.append((cs, tgt))
            inst.falls_through = False
            y = f"m.poll_yield_at(0x{cs:04x}u, 0x{tgt:04x}u);" if rel < 0 else ""
            stmt = f"{{ {y} goto L_{tgt:04x}; }}"
        elif op == 0xEC: stmt = "c.set_al(m.io_in8(c.dx()));"
        elif op == 0xED: stmt = "c.set_ax(m.io_in16(c.dx()));"
        elif op == 0xEE: stmt = "m.io_out8(c.dx(), c.al());"
        elif op == 0xEF: stmt = "m.io_out16(c.dx(), c.ax());"

        # --- 14. Flags ---
        elif op == 0xF5: stmt = "c.cf = !c.cf;"
        elif op == 0xF8: stmt = "c.cf = false;"
        elif op == 0xF9: stmt = "c.cf = true;"
        elif op == 0xFA: stmt = "c.iflag = false;"
        elif op == 0xFB: stmt = "c.iflag = true;"
        elif op == 0xFC: stmt = "c.df = false;"
        elif op == 0xFD: stmt = "c.df = true;"
        elif op == 0xF4:
            next_ip = (ip + (pos - boff0)) & 0xFFFF
            stmt = f"m.poll_yield_at(0x{cs:04x}u, 0x{next_ip:04x}u, true);"

        # --- 15. Group 3 (F6/F7: TEST, NOT, NEG, MUL, IMUL, DIV, IDIV) ---
        elif op in (0xF6, 0xF7):
            bits = 8 if op == 0xF6 else wbits
            mod, sop, rm, seg, ea, _ = decode_modrm()
            ut = f"uint{bits}_t"
            if sop in (0, 1):  # TEST r/m, imm
                imm = r8() if bits == 8 else (r32() if bits == 32 else r16())
                stmt = f"(void)op_logic{bits}(c, ({rm_read(mod, rm, seg, ea, bits)}) & 0x{imm:x}u);"
            elif sop == 2:  # NOT
                if mod == 3: stmt = rm_write(mod, rm, seg, ea, bits, f"{ut}(~({rm_read(mod, rm, seg, ea, bits)}))")
                else: stmt = f"{{ uint16_t _s={seg}, _ea={ea}; m.mem_w{bits}(_s, _ea, {ut}(~m.mem_r{bits}(_s, _ea))); }}"
            elif sop == 3:  # NEG
                if mod == 3: stmt = rm_write(mod, rm, seg, ea, bits, f"op_sub{bits}(c, 0, {rm_read(mod, rm, seg, ea, bits)})")
                else: stmt = f"{{ uint16_t _s={seg}, _ea={ea}; {ut} _v=op_sub{bits}(c, 0, m.mem_r{bits}(_s, _ea)); m.mem_w{bits}(_s, _ea, _v); }}"
            elif sop == 4:  # MUL
                src = rm_read(mod, rm, seg, ea, bits)
                if bits == 8:
                    stmt = f"{{ uint16_t _r=uint16_t(c.al()) * uint16_t({src}); c.set_ax(_r); c.cf=c.of=(c.ah()!=0); }}"
                elif bits == 16:
                    stmt = f"{{ uint32_t _r=uint32_t(c.ax()) * uint32_t({src}); c.set_ax(uint16_t(_r)); c.set_dx(uint16_t(_r>>16)); c.cf=c.of=(c.dx()!=0); }}"
                else:
                    stmt = f"{{ uint64_t _r=uint64_t(c.eax) * uint64_t({src}); c.eax=uint32_t(_r); c.edx=uint32_t(_r>>32); c.cf=c.of=(c.edx!=0); }}"
            elif sop == 5:  # IMUL
                src = rm_read(mod, rm, seg, ea, bits)
                if bits == 8:
                    stmt = f"{{ int16_t _r=int16_t(int8_t(c.al())) * int16_t(int8_t({src})); c.set_ax(uint16_t(_r)); c.cf=c.of=(_r!=int16_t(int8_t(_r))); }}"
                elif bits == 16:
                    stmt = f"{{ int32_t _r=int32_t(int16_t(c.ax())) * int32_t(int16_t({src})); c.set_ax(uint16_t(_r)); c.set_dx(uint16_t(uint32_t(_r)>>16)); c.cf=c.of=(_r!=int32_t(int16_t(_r))); }}"
                else:
                    stmt = f"{{ int64_t _r=int64_t(int32_t(c.eax)) * int64_t(int32_t({src})); c.eax=uint32_t(_r); c.edx=uint32_t(uint64_t(_r)>>32); c.cf=c.of=(_r!=int64_t(int32_t(_r))); }}"
            elif sop == 6:  # DIV
                src = rm_read(mod, rm, seg, ea, bits)
                if bits == 8:
                    stmt = f"{{ uint8_t _d={src}; if(_d){{ uint16_t _n=c.ax(); c.set_al(uint8_t(_n/_d)); c.set_ah(uint8_t(_n%_d)); }} }}"
                elif bits == 16:
                    stmt = f"{{ uint16_t _d={src}; if(_d){{ uint32_t _n=(uint32_t(c.dx())<<16)|c.ax(); c.set_ax(uint16_t(_n/_d)); c.set_dx(uint16_t(_n%_d)); }} }}"
                else:
                    stmt = f"{{ uint32_t _d={src}; if(_d){{ uint64_t _n=(uint64_t(c.edx)<<32)|c.eax; c.eax=uint32_t(_n/_d); c.edx=uint32_t(_n%_d); }} }}"
            else:  # IDIV
                src = rm_read(mod, rm, seg, ea, bits)
                if bits == 8:
                    stmt = f"{{ int8_t _d=int8_t({src}); if(_d){{ int16_t _n=int16_t(c.ax()); c.set_al(uint8_t(int8_t(_n/_d))); c.set_ah(uint8_t(int8_t(_n%_d))); }} }}"
                elif bits == 16:
                    stmt = f"{{ int16_t _d=int16_t({src}); if(_d){{ int32_t _n=int32_t((uint32_t(c.dx())<<16)|c.ax()); c.set_ax(uint16_t(int16_t(_n/_d))); c.set_dx(uint16_t(int16_t(_n%_d))); }} }}"
                else:
                    stmt = f"{{ int32_t _d=int32_t({src}); if(_d){{ int64_t _n=int64_t((uint64_t(c.edx)<<32)|c.eax); c.eax=uint32_t(int32_t(_n/_d)); c.edx=uint32_t(int32_t(_n%_d)); }} }}"

        # --- 16. Group 4 & 5 (FE / FF) ---
        elif op == 0xFE:
            mod, sop, rm, seg, ea, _ = decode_modrm()
            if sop in (0, 1):
                fn = "op_inc8" if sop == 0 else "op_dec8"
                if mod == 3: stmt = rm_write(mod, rm, seg, ea, 8, f"{fn}(c, {rm_read(mod, rm, seg, ea, 8)})")
                else: stmt = f"{{ uint16_t _s={seg}, _ea={ea}; uint8_t _v={fn}(c, m.mem_r8(_s, _ea)); m.mem_w8(_s, _ea, _v); }}"
        elif op == 0xFF:
            mod, sop, rm, seg, ea, disp_val = decode_modrm()
            next_ip = (ip + (pos - boff0)) & 0xFFFF
            if sop in (0, 1):  # INC / DEC
                fn = f"op_inc{wbits}" if sop == 0 else f"op_dec{wbits}"
                if mod == 3: stmt = rm_write(mod, rm, seg, ea, wbits, f"{fn}(c, {rm_read(mod, rm, seg, ea, wbits)})")
                else: stmt = f"{{ uint16_t _s={seg}, _ea={ea}; {wtype} _v={fn}(c, m.mem_r{wbits}(_s, _ea)); m.mem_w{wbits}(_s, _ea, _v); }}"
            elif sop == 2:  # CALL near indirect
                stmt = f"{{ uint16_t _tip={rm_read(mod, rm, seg, ea, 16)}; m.push16(0x{next_ip:04x}u); if (!run_call(m, 0x{cs:04x}u, _tip, 0x{cs:04x}u, 0x{next_ip:04x}u)) return false; }}"
            elif sop == 3:  # CALL far indirect m16:16
                if mod == 3: return None
                stmt = f"{{ uint16_t _s={seg}, _ea={ea}; uint16_t _tip=m.mem_r16(_s, _ea), _tcs=m.mem_r16(_s, uint16_t(_ea+2)); m.push16(0x{cs:04x}u); m.push16(0x{next_ip:04x}u); if (!run_call(m, _tcs, _tip, 0x{cs:04x}u, 0x{next_ip:04x}u)) return false; }}"
            elif sop == 4:  # JMP near indirect (often C switch table!)
                inst.falls_through = False
                inst.is_ind_jmp = True
                inst.ind_jmp_info = (mod, rm, seg, disp_val)
                stmt = f"{{ uint16_t _tip={rm_read(mod, rm, seg, ea, 16)}; m.jump_dispatch(0x{cs:04x}u, _tip); return false; }}"
            elif sop == 5:  # JMP far indirect m16:16
                if mod == 3: return None
                inst.falls_through = False
                stmt = f"{{ uint16_t _s={seg}, _ea={ea}; uint16_t _tip=m.mem_r16(_s, _ea), _tcs=m.mem_r16(_s, uint16_t(_ea+2)); m.jump_dispatch(_tcs, _tip); return false; }}"
            elif sop == 6:  # PUSH r/m
                stmt = f"m.push{wbits}({rm_read(mod, rm, seg, ea, wbits)});"

        # --- 17. Two-byte 0x0F opcodes (386: Jcc rel16, MOVZX/SX, IMUL, SHLD/SHRD, SETcc, BT/S/R/C) ---
        elif op == 0x0F:
            op2 = r8()
            if 0x80 <= op2 <= 0x8F:  # Jcc rel16
                rel = s16(r16())
                next_ip = (ip + (pos - boff0)) & 0xFFFF
                tgt = (next_ip + rel) & 0xFFFF
                inst.targets.append((cs, tgt))
                y = f"m.poll_yield_at(0x{cs:04x}u, 0x{tgt:04x}u);" if rel < 0 else ""
                stmt = f"if ({COND_FN[op2 - 0x80]}) {{ {y} goto L_{tgt:04x}; }}"
            elif 0x90 <= op2 <= 0x9F:  # SETcc
                mod, reg, rm, seg, ea, _ = decode_modrm()
                stmt = rm_write(mod, rm, seg, ea, 8, f"({COND_FN[op2 - 0x90]} ? 1u : 0u)")
            elif op2 == 0xA0: stmt = "m.push16(c.fs);"
            elif op2 == 0xA1: stmt = "c.fs = m.pop16();"
            elif op2 == 0xA8: stmt = "m.push16(c.gs);"
            elif op2 == 0xA9: stmt = "c.gs = m.pop16();"
            elif op2 in (0xA4, 0xA5):  # SHLD
                mod, reg, rm, seg, ea, _ = decode_modrm()
                cnt = f"0x{r8():02x}u" if op2 == 0xA4 else "c.cl()"
                if mod == 3:
                    stmt = rm_write(mod, rm, seg, ea, 16, f"op_shld16(c, {rm_read(mod, rm, seg, ea, 16)}, {reg_get(reg, 16)}, {cnt})")
                else:
                    stmt = f"{{ uint16_t _s={seg}, _ea={ea}; uint16_t _v=op_shld16(c, m.mem_r16(_s, _ea), {reg_get(reg, 16)}, {cnt}); m.mem_w16(_s, _ea, _v); }}"
            elif op2 in (0xAC, 0xAD):  # SHRD
                mod, reg, rm, seg, ea, _ = decode_modrm()
                cnt = f"0x{r8():02x}u" if op2 == 0xAC else "c.cl()"
                if mod == 3:
                    stmt = rm_write(mod, rm, seg, ea, 16, f"op_shrd16(c, {rm_read(mod, rm, seg, ea, 16)}, {reg_get(reg, 16)}, {cnt})")
                else:
                    stmt = f"{{ uint16_t _s={seg}, _ea={ea}; uint16_t _v=op_shrd16(c, m.mem_r16(_s, _ea), {reg_get(reg, 16)}, {cnt}); m.mem_w16(_s, _ea, _v); }}"
            elif op2 == 0xAF:  # IMUL r, r/m
                mod, reg, rm, seg, ea, _ = decode_modrm()
                src = rm_read(mod, rm, seg, ea, wbits)
                if op32:
                    stmt = f"{{ int64_t _r=int64_t(int32_t({reg_get(reg,32)})) * int64_t(int32_t({src})); c.cf=c.of=(_r!=int64_t(int32_t(_r))); {reg_set(reg, 32, 'uint32_t(_r)')} }}"
                else:
                    stmt = f"{{ int32_t _r=int32_t(int16_t({reg_get(reg,16)})) * int32_t(int16_t({src})); c.cf=c.of=(_r!=int32_t(int16_t(_r))); {reg_set(reg, 16, 'uint16_t(_r)')} }}"
            elif op2 == 0xB6:  # MOVZX r16/32, r/m8
                mod, reg, rm, seg, ea, _ = decode_modrm()
                stmt = reg_set(reg, wbits, f"{wtype}({rm_read(mod, rm, seg, ea, 8)})")
            elif op2 == 0xB7:  # MOVZX r32, r/m16
                mod, reg, rm, seg, ea, _ = decode_modrm()
                stmt = reg_set(reg, wbits, f"{wtype}({rm_read(mod, rm, seg, ea, 16)})")
            elif op2 == 0xBE:  # MOVSX r16/32, r/m8
                mod, reg, rm, seg, ea, _ = decode_modrm()
                stmt = reg_set(reg, wbits, f"{wtype}(int32_t(int8_t({rm_read(mod, rm, seg, ea, 8)})))")
            elif op2 == 0xBF:  # MOVSX r32, r/m16
                mod, reg, rm, seg, ea, _ = decode_modrm()
                stmt = reg_set(reg, wbits, f"{wtype}(int32_t(int16_t({rm_read(mod, rm, seg, ea, 16)})))")

        if stmt is None:
            return None

        inst.length = pos - boff0
        inst.next_ip = (ip + inst.length) & 0xFFFF
        inst.code = stmt
        return inst


def discover_cfg(img: MzImage, extra_seeds):
    dec = Decoder(img)
    insts = {}  # (cs, ip) -> Inst
    visited = set()
    entries = set()  # (cs, ip) that can be called/jumped across functions
    q = deque()

    def add_seed(cs, ip, is_entry=False):
        if not img.valid_code(cs, ip):
            return
        if is_entry:
            entries.add((cs, ip))
        if (cs, ip) not in visited:
            visited.add((cs, ip))
            q.append((cs, ip))

    # 1. MZ entry point
    add_seed(img.entry_cs, img.entry_ip, is_entry=True)

    # 2. Extra runtime-discovered seeds (if any)
    for cs, ip in extra_seeds:
        add_seed(cs, ip, is_entry=True)

    # 3. Scan DGROUP and code relocations for far function pointers:
    #    (a) DGROUP tables: EVERY (off16, seg16) where seg16 is in [LOAD_SEG .. dgroup_seg)
    #        is a far code pointer (COD opcode handlers, battle w17 effects, reaction wrappers, etc.)!
    #    (b) Code pushes & struct assignments: `68 seg16; 68/6a off`, `C7 .. seg16; C7 .. off`
    PROLOGUES = (b"\x55\x8b\xec", b"\xc8", b"\x56\x57\x1e", b"\x1e\x56\x57", b"\xfa\x8c", b"\x60\x1e",
                 b"\x55\x89\xe5", b"\x56\x57", b"\x33\xc0\xcb", b"\xb8")
    for boff, rel_seg in img.relocs:
        if LOAD_SEG <= rel_seg < img.dgroup_seg:
            if boff >= img.code_end and boff >= 2:
                off16 = img.u16(boff - 2)
                if img.valid_code(rel_seg, off16):
                    add_seed(rel_seg, off16, is_entry=True)
            elif boff >= 1 and boff + 4 <= img.code_end:
                if img.body[boff - 1] == 0x68:
                    nxt = img.body[boff + 2]
                    off_cand = None
                    if nxt == 0x68 and boff + 5 <= img.code_end:
                        off_cand = img.u16(boff + 3)
                    elif nxt == 0x6A and boff + 4 <= img.code_end:
                        off_cand = s8(img.body[boff + 3]) & 0xFFFF
                    if off_cand is not None and img.valid_code(rel_seg, off_cand):
                        tboff = img.lin_to_body(rel_seg, off_cand)
                        if any(img.body[tboff:tboff+len(p)] == p for p in PROLOGUES):
                            add_seed(rel_seg, off_cand, is_entry=True)
                if boff + 5 <= img.code_end and img.body[boff + 2] == 0xC7:
                    modrm2 = img.body[boff + 3]
                    mod2 = (modrm2 >> 6) & 3
                    rm2 = modrm2 & 7
                    if mod2 == 0 and rm2 != 6: imm_off = boff + 4
                    elif mod2 == 1: imm_off = boff + 5
                    elif mod2 == 2 or (mod2 == 0 and rm2 == 6): imm_off = boff + 6
                    else: imm_off = -1
                    if imm_off >= 0 and imm_off + 2 <= img.code_end:
                        off_cand = img.u16(imm_off)
                        if img.valid_code(rel_seg, off_cand):
                            tboff = img.lin_to_body(rel_seg, off_cand)
                            if any(img.body[tboff:tboff+len(p)] == p for p in PROLOGUES):
                                add_seed(rel_seg, off_cand, is_entry=True)
                if boff >= 8 and img.body[boff - 4] == 0xC7 and img.body[boff - 8] == 0xC7:
                    off_cand = img.u16(boff - 6)
                    if img.valid_code(rel_seg, off_cand):
                        tboff = img.lin_to_body(rel_seg, off_cand)
                        if any(img.body[tboff:tboff+len(p)] == p for p in PROLOGUES):
                            add_seed(rel_seg, off_cand, is_entry=True)

    # 5. Recursive descent with automatic Borland switch-table recovery!
    # Keep track of recent CMP imm bounds per basic block to decode `jmp word ptr cs:[bx+tbl]`
    switch_tables_seen = set()
    undecoded = []

    def run_bfs():
        while q:
            cs, ip = q.popleft()
            ins = dec.decode_one(cs, ip)
            if ins is None:
                boff = img.lin_to_body(cs, ip)
                if 0 <= boff < img.code_end:
                    undecoded.append((cs, ip, img.body[boff:boff+4].hex()))
                continue
            insts[(cs, ip)] = ins

            # Follow jump targets
            for tcs, tip in ins.targets:
                add_seed(tcs, tip, is_entry=(tcs != cs))

            # Follow call targets
            for tcs, tip in ins.call_targets:
                add_seed(tcs, tip, is_entry=True)

            # Detect `INT F1h` / `INT F2h` callback registration inside the CURRENT CS segment:
            # e.g. `mov dx, imm16; ... int 0xf1` or `mov bx, imm16; ... int 0xf2`
            if "m.handle_int(0xf1u)" in ins.code or "m.handle_int(0xf2u)" in ins.code:
                boff = img.lin_to_body(cs, ip)
                reg_op = 0xBA if "0xf1u" in ins.code else 0xBB
                for back in range(2, 16):
                    p = boff - back
                    if p >= 0 and img.body[p] == reg_op:
                        cb_ip = img.u16(p + 1)
                        if img.valid_code(cs, cb_ip):
                            add_seed(cs, cb_ip, is_entry=True)
                        break

            # Recover Borland C switch jump tables (BOTH sparse loop-search AND dense indexed!):
            if ins.is_ind_jmp and ins.ind_jmp_info:
                mod, rm, seg, disp = ins.ind_jmp_info
                if mod in (1, 2) and seg == "c.cs" and disp is not None:
                    key = (cs, ip, disp)
                    if key not in switch_tables_seen:
                        switch_tables_seen.add(key)
                        boff = img.lin_to_body(cs, ip)
                        # Pattern A (Sparse switch): `b9 N_lo N_hi` (mov cx, N) + `bb tbl_lo tbl_hi` (mov bx, val_tbl)
                        # followed within 32 bytes by `2e ff 67/a7 disp` -> target table at CS:(val_tbl + disp), N entries!
                        sparse_found = False
                        for b in range(6, 36):
                            p = boff - b
                            if p < 0 or p + 6 > img.code_end:
                                break
                            if img.body[p] == 0xB9 and img.body[p + 3] == 0xBB:
                                n_cases = img.u16(p + 1)
                                val_tbl = img.u16(p + 4)
                                if 1 <= n_cases <= 256:
                                    disp_u = disp if mod == 2 else (disp & 0xFF)
                                    tgt_tbl = (val_tbl + disp_u) & 0xFFFF
                                    tbl_boff = img.lin_to_body(cs, tgt_tbl)
                                    for idx in range(n_cases):
                                        eo = tbl_boff + idx * 2
                                        if eo + 2 > img.code_end:
                                            break
                                        case_ip = img.u16(eo)
                                        if img.valid_code(cs, case_ip):
                                            add_seed(cs, case_ip, is_entry=True)
                                    sparse_found = True
                                    break
                        # Pattern B (Dense switch): `cmp reg, max_case; ja default; shl bx, 1; jmp word ptr cs:[bx + tbl]`
                        if not sparse_found and mod == 2:
                            max_cases = None
                            for b in range(3, 28):
                                p = boff - b
                                if p < 0:
                                    break
                                if img.body[p] == 0x83 and 0xF8 <= img.body[p + 1] <= 0xFF:
                                    max_cases = img.body[p + 2] + 1
                                    break
                                if img.body[p] == 0x83 and 0xE0 <= img.body[p + 1] <= 0xE7:
                                    max_cases = img.body[p + 2] + 1
                                    break
                                if img.body[p] == 0x3D:
                                    v = img.u16(p + 1)
                                    if 1 <= v <= 256:
                                        max_cases = v + 1
                                        break
                                if img.body[p] == 0x81 and 0xF8 <= img.body[p + 1] <= 0xFF:
                                    v = img.u16(p + 2)
                                    if 1 <= v <= 256:
                                        max_cases = v + 1
                                        break
                            if max_cases is not None:
                                tbl_boff = img.lin_to_body(cs, disp)
                                for idx in range(max_cases):
                                    eo = tbl_boff + idx * 2
                                    if eo + 2 > img.code_end:
                                        break
                                    case_ip = img.u16(eo)
                                    if img.valid_code(cs, case_ip):
                                        add_seed(cs, case_ip, is_entry=True)

            # Fallthrough
            if ins.falls_through:
                add_seed(cs, ins.next_ip, is_entry=False)

    run_bfs()

    # 6. Secondary prologue recovery pass: sweep uncovered code-segment gaps for
    #    Borland C function prologues (`ENTER imm16, 0` / `PUSH BP; MOV BP, SP`)
    #    so late-game event/spell/boss indirect targets reach ~99.2% static coverage
    #    with zero undecoded instructions!
    for _pass in range(2):
        used_cs = sorted(set(cs for cs, _ in insts.keys()))
        if not used_cs:
            break
        covered = bytearray(img.code_end)
        for (cs, ip), ins in insts.items():
            boff = img.lin_to_body(cs, ip)
            sz = (ins.next_ip - ip) & 0xFFFF
            end_b = min(img.code_end, boff + sz)
            for k in range(max(0, boff), end_b):
                covered[k] = 1
        added = 0
        i = 0
        limit = img.code_end - 4
        while i < limit:
            if not covered[i]:
                b0 = img.body[i]
                is_enter = (b0 == 0xC8 and img.body[i + 3] == 0x00)
                is_frame = (b0 == 0x55 and img.body[i + 1:i + 3] in (b"\x8b\xec", b"\x89\xe5"))
                if is_enter or is_frame:
                    best_cs = None
                    for cs in used_cs:
                        base = (cs - LOAD_SEG) * 16
                        if base <= i < base + 0x10000:
                            best_cs = cs
                    if best_cs is not None:
                        cand_ip = i - (best_cs - LOAD_SEG) * 16
                        if (best_cs, cand_ip) not in visited:
                            add_seed(best_cs, cand_ip, is_entry=True)
                            added += 1
                    i += 4
                    continue
            i += 1
        if added == 0:
            break
        run_bfs()

    return insts, entries, undecoded


def emit_cpp(module_name: str, mod_id: int, dat_filename: str, img: MzImage, insts: dict, entries: set, out_path: str, hot_out_path: str = None, hot_segs: set = None):
    import re
    # Group instructions by CS segment, then partition each CS segment into
    # strongly-connected / reachable local chunks (connected by local jumps/fallthroughs,
    # NOT calls!) so each C++ function is small (natural subroutine size -> 10x faster GCC -O2!).
    by_cs = {}
    for (cs, ip), ins in insts.items():
        by_cs.setdefault(cs, {})[ip] = ins

    chunks = []  # list of (chunk_id, cs, sorted_ips, ip_set)
    ip_to_chunk = {}  # (cs, ip) -> chunk_id

    for cs in sorted(by_cs.keys()):
        seg_insts = by_cs[cs]
        # Build undirected adjacency of local flow (fallthrough + intra-CS jumps)
        adj = {ip: set() for ip in seg_insts}
        for ip, ins in seg_insts.items():
            if ins.falls_through and ins.next_ip in seg_insts:
                adj[ip].add(ins.next_ip)
                adj[ins.next_ip].add(ip)
            for tcs, tip in ins.targets:
                if tcs == cs and tip in seg_insts:
                    adj[ip].add(tip)
                    adj[tip].add(ip)
        seen = set()
        for ip0 in sorted(seg_insts.keys()):
            if ip0 in seen:
                continue
            comp = []
            stk = [ip0]
            seen.add(ip0)
            while stk:
                u = stk.pop()
                comp.append(u)
                for v in adj[u]:
                    if v not in seen:
                        seen.add(v)
                        stk.append(v)
            comp.sort()
            # Keep C++ functions compact (<= 400 insts) for fast -O2 compile and Vita 32KB L1 I-cache!
            CHUNK_MAX = 400
            for start in range(0, len(comp), CHUNK_MAX):
                sub = comp[start:start + CHUNK_MAX]
                cid = len(chunks)
                sub_set = set(sub)
                chunks.append((cid, cs, sub, sub_set))
                for u in sub:
                    ip_to_chunk[(cs, u)] = cid

    goto_re = re.compile(r"goto L_([0-9a-f]{4});")

    # Track every switch-reachable entry IP per chunk for dispatch_entry
    chunk_entries = {cid: set() for cid, _, _, _ in chunks}
    for (cs, ip) in entries:
        cid = ip_to_chunk.get((cs, ip))
        if cid is not None:
            chunk_entries[cid].add(ip)

    # Also add any cross-chunk jump/fallthrough targets to chunk_entries!
    for cid, cs, sub, sub_set in chunks:
        seg_insts = by_cs[cs]
        for ip in sub:
            ins = seg_insts[ip]
            for tcs, tip in ins.targets:
                if tcs == cs and tip not in sub_set:
                    tcid = ip_to_chunk.get((cs, tip))
                    if tcid is not None:
                        chunk_entries[tcid].add(tip)
            if ins.falls_through and ins.next_ip not in sub_set:
                tcid = ip_to_chunk.get((cs, ins.next_ip))
                if tcid is not None:
                    chunk_entries[tcid].add(ins.next_ip)
        chunk_entries[cid].add(sub[0])
        for idx, ip in enumerate(sub):
            ins = seg_insts[ip]
            for tcs, tip in ins.targets:
                if tcs == cs and tip in sub_set:
                    chunk_entries[cid].add(tip)
            if ins.falls_through and ins.next_ip in sub_set:
                next_emitted = sub[idx + 1] if idx + 1 < len(sub) else None
                if next_emitted != ins.next_ip:
                    chunk_entries[cid].add(ins.next_ip)
            # Register every CALL return address (and HLT next_ip) as a native dispatch entry so
            # stackless snapshot resume unwinds through compiled C++ at 100% native speed!
            if ins.falls_through and ("run_call(" in ins.code or "poll_yield_at(" in ins.code):
                rcid = ip_to_chunk.get((cs, ins.next_ip))
                if rcid is not None:
                    chunk_entries[rcid].add(ins.next_ip)

    chunk_fn_name = {cid: f"fn_{cid}_{cs:04x}_{sub[0]:04x}" for cid, cs, sub, _ in chunks}
    run_call_re = re.compile(
        r"run_call\(m, 0x([0-9a-f]{4})u, 0x([0-9a-f]{4})u, 0x([0-9a-f]{4})u, 0x([0-9a-f]{4})u\)"
    )

    def emit_chunk_fn(f, cid, cs, sub, sub_set, linkage, direct_cs_filter=None):
        seg_insts = by_cs[cs]
        lbls = chunk_entries[cid]
        sw = sorted(lbls)
        f.write(f"__attribute__((noinline)) {linkage}bool fn_{cid}_{cs:04x}_{sub[0]:04x}(Machine& m, uint16_t start_ip) {{\n")
        f.write("    CpuState& c = m.cpu;\n")
        f.write(f"    c.cs = 0x{cs:04x}u;\n")
        if len(sw) == 1:
            f.write(f"    if (start_ip != 0x{sw[0]:04x}u) return false;\n")
        else:
            f.write("    switch (start_ip) {\n")
            for tip in sw:
                f.write(f"        case 0x{tip:04x}u: goto L_{tip:04x};\n")
            f.write("        default: return false;\n")
            f.write("    }\n")

        def rewrite_goto(match):
            tip = int(match.group(1), 16)
            if tip in sub_set:
                return f"goto L_{tip:04x};"
            return f"{{ m.jump_dispatch(0x{cs:04x}u, 0x{tip:04x}u); return false; }}"

        def rewrite_direct_call(match):
            tcs = int(match.group(1), 16)
            tip = int(match.group(2), 16)
            ecs = match.group(3)
            eip = match.group(4)
            if direct_cs_filter is not None and tcs not in direct_cs_filter:
                return match.group(0)
            tcid = ip_to_chunk.get((tcs, tip))
            if tcid is not None and tip in chunk_entries[tcid]:
                return f"run_call_direct(m, &{chunk_fn_name[tcid]}, 0x{tcs:04x}u, 0x{tip:04x}u, 0x{ecs}u, 0x{eip}u)"
            return match.group(0)

        orfield_fast_hooks = {
            (0x1278, 0x019d): "if (m.try_orfield_fast_ems_map_all()) return true;",
            (0x1278, 0x01d8): "if (m.try_orfield_fast_ems_map_one()) return true;",
            (0x1f05, 0x0282): "if (m.try_orfield_fast_load_fmap()) return true;",
            (0x2170, 0x000b): (
                "if (::orfd::recomp::g_orfd_overworld_no_encounter && "
                "m.shared_state()[0x0BB0] == 0 && m.shared_state()[0x0BB1] == 0 && "
                "m.mem_r16(c.ds, 0x0072u) == 1u) "
                "{ c.set_ax(0u); uint16_t _rip=m.pop16(), _rcs=m.pop16(); c.cs=_rcs; c.ip=_rip; return true; }"
            ),
            # 60Hz Smooth-Scroll 3-layer separation & exact Overworld 8px half-step hooks (read-only)
            (0x1299, 0x07c4): "m.orfield_on_sprites_begin();",
            (0x1299, 0x08b6): "m.orfield_on_fg_npcs_end();",
            (0x1299, 0x08cc): "m.orfield_on_sprites_end();",
            (0x1299, 0x0b92): "m.orfield_on_sprite_draw_enter();",
            (0x1299, 0x0c24): "m.orfield_on_sprite_draw_exit();",
            (0x1f05, 0x0978): "m.orfield_arm_overworld_scroll(8, 0);",
            (0x1f05, 0x0d29): "m.orfield_arm_overworld_scroll(-8, 0);",
            (0x1f05, 0x11c8): "m.orfield_arm_overworld_scroll(0, 8);",
            (0x1f05, 0x1691): "m.orfield_arm_overworld_scroll(0, -8);",
        } if module_name.upper() == "ORFIELD" else {}

        for idx, ip in enumerate(sub):
            ins = seg_insts[ip]
            if ip in lbls:
                f.write(f"L_{ip:04x}:\n")
            hook_stmt = orfield_fast_hooks.get((cs, ip))
            if hook_stmt:
                f.write(f"    {hook_stmt}\n")
            code_str = goto_re.sub(rewrite_goto, ins.code)
            if "run_call(" in code_str:
                code_str = run_call_re.sub(rewrite_direct_call, code_str)
            f.write(f"    {code_str}\n")
            if ins.falls_through:
                next_emitted = sub[idx + 1] if idx + 1 < len(sub) else None
                if next_emitted != ins.next_ip:
                    if ins.next_ip in sub_set:
                        f.write(f"    goto L_{ins.next_ip:04x};\n")
                    else:
                        f.write(f"    {{ m.jump_dispatch(0x{cs:04x}u, 0x{ins.next_ip:04x}u); return false; }}\n")
        f.write("    return false;\n")
        f.write("}\n\n")

    def write_if_changed(path, text):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        if os.path.exists(path):
            try:
                if open(path, "r").read() == text:
                    return
            except OSError:
                pass
        with open(path, "w") as out_f:
            out_f.write(text)

    # Helper macro/runtime header shared by main TU and optional -O2 hot segment TU
    run_call_src = """static inline bool run_call(Machine& m, uint16_t tcs, uint16_t tip, uint16_t ecs, uint16_t eip) {
    m.poll_yield_at(tcs, tip);
    uint16_t cs = tcs, ip = tip;
    for (;;) {
        m.cpu.dispatch_redirect = false;
        if (!dispatch_entry(m, cs, ip)) {
            if (!m.cpu.halt_module && m.cpu.dispatch_redirect) {
                cs = m.cpu.cs;
                ip = m.cpu.ip;
                continue;
            }
            return false;
        }
        if (m.cpu.halt_module) return false;
        if (m.cpu.dispatch_redirect) {
            cs = m.cpu.cs;
            ip = m.cpu.ip;
            continue;
        }
        if (m.cpu.cs == ecs && m.cpu.ip == eip) return true;
        m.cpu.dispatch_redirect = true;
        return false;
    }
}

static inline bool run_call_direct(Machine& m, bool (*fn)(Machine&, uint16_t), uint16_t tcs, uint16_t tip, uint16_t ecs, uint16_t eip) {
    m.poll_yield_at(tcs, tip);
    m.cpu.dispatch_redirect = false;
    if (fn(m, tip)) {
        if (m.cpu.halt_module) return false;
        if (!m.cpu.dispatch_redirect) {
            if (m.cpu.cs == ecs && m.cpu.ip == eip) return true;
            m.cpu.dispatch_redirect = true;
            return false;
        }
    } else {
        if (m.cpu.halt_module || !m.cpu.dispatch_redirect) return false;
    }
    uint16_t cs = m.cpu.cs, ip = m.cpu.ip;
    for (;;) {
        m.cpu.dispatch_redirect = false;
        if (!dispatch_entry(m, cs, ip)) {
            if (!m.cpu.halt_module && m.cpu.dispatch_redirect) {
                cs = m.cpu.cs;
                ip = m.cpu.ip;
                continue;
            }
            return false;
        }
        if (m.cpu.halt_module) return false;
        if (m.cpu.dispatch_redirect) {
            cs = m.cpu.cs;
            ip = m.cpu.ip;
            continue;
        }
        if (m.cpu.cs == ecs && m.cpu.ip == eip) return true;
        m.cpu.dispatch_redirect = true;
        return false;
    }
}\n\n"""

    split_hot = bool(hot_out_path)
    hot_set = hot_segs if hot_segs else {LOAD_SEG}
    hot_chunks = [ch for ch in chunks if ch[1] in hot_set] if split_hot else []
    main_chunks = [ch for ch in chunks if ch[1] not in hot_set] if split_hot else chunks

    import io
    if split_hot:
        hbuf = io.StringIO()
        hbuf.write(f"// Auto-generated HOT segments ({','.join(f'0x{s:04x}' for s in sorted(hot_set))}) (-O2) for {module_name} ({dat_filename})\n")
        hbuf.write('#include "orfd_hal.hpp"\n\n')
        hbuf.write(f"namespace orfd::recomp::mod_{module_name.lower()} {{\n\n")
        hbuf.write("bool dispatch_entry(Machine& m, uint16_t cs, uint16_t ip);\n\n")
        hbuf.write(run_call_src)
        for cid, cs, sub, _ in hot_chunks:
            hbuf.write(f"bool fn_{cid}_{cs:04x}_{sub[0]:04x}(Machine& m, uint16_t start_ip);\n")
        hbuf.write("\n")
        for cid, cs, sub, sub_set in hot_chunks:
            emit_chunk_fn(hbuf, cid, cs, sub, sub_set, "", direct_cs_filter=hot_set)
        hbuf.write(f"}} // namespace orfd::recomp::mod_{module_name.lower()}\n")
        write_if_changed(hot_out_path, hbuf.getvalue())

    buf = io.StringIO()
    f = buf
    f.write(f"// Auto-generated lifted native module for {module_name} ({dat_filename})\n")
    f.write(f"// Discovered instructions: {len(insts)}, chunks: {len(chunks)}, entry points: {len(entries)}\n")
    f.write('#include "orfd_hal.hpp"\n')
    f.write("#include <cstdio>\n\n")
    if module_name.upper() == "ORFIELD":
        f.write("namespace orfd::recomp { extern bool g_orfd_overworld_no_encounter; }\n\n")
    f.write(f"namespace orfd::recomp::mod_{module_name.lower()} {{\n\n")

    disp_link = "" if split_hot else "static "
    f.write(f"{disp_link}bool dispatch_entry(Machine& m, uint16_t cs, uint16_t ip);\n\n")
    f.write(run_call_src)

    for cid, cs, sub, _ in chunks:
        if split_hot and cs in hot_set:
            f.write(f"bool fn_{cid}_{cs:04x}_{sub[0]:04x}(Machine& m, uint16_t start_ip);\n")
        else:
            f.write(f"__attribute__((noinline)) static bool fn_{cid}_{cs:04x}_{sub[0]:04x}(Machine& m, uint16_t start_ip);\n")
    f.write("\n")

    for cid, cs, sub, sub_set in main_chunks:
        emit_chunk_fn(f, cid, cs, sub, sub_set, "static ")

    # Emit sorted binary-search dispatch table (O(1) compile time + tiny I-cache footprint!)
    table = []
    for cid, cs, sub, _ in chunks:
        for tip in chunk_entries[cid]:
            table.append(((cs << 16) | tip, f"fn_{cid}_{cs:04x}_{sub[0]:04x}"))
    table.sort(key=lambda x: x[0])

    f.write("using ChunkFn = bool (*)(Machine&, uint16_t);\n")
    f.write("struct DispatchRec { uint32_t key; ChunkFn fn; };\n")
    f.write(f"static const DispatchRec kDispatchTable[{len(table)}] = {{\n")
    for key, fn_name in table:
        f.write(f"    {{0x{key:08x}u, &{fn_name}}},\n")
    f.write("};\n\n")

    f.write(f"{disp_link}bool dispatch_entry(Machine& m, uint16_t cs, uint16_t ip) {{\n")
    f.write("    const uint32_t key = (uint32_t(cs) << 16) | ip;\n")
    f.write(f"    size_t lo = 0, hi = {len(table)}u;\n")
    f.write("    while (lo < hi) {\n")
    f.write("        const size_t mid = lo + ((hi - lo) >> 1);\n")
    f.write("        if (kDispatchTable[mid].key < key) lo = mid + 1;\n")
    f.write("        else hi = mid;\n")
    f.write("    }\n")
    f.write(f"    if (lo < {len(table)}u && kDispatchTable[lo].key == key) {{\n")
    f.write("        return kDispatchTable[lo].fn(m, ip);\n")
    f.write("    }\n")
    f.write("    // Clean-room x86-16 safety fallback interpreter for any rare dynamically-computed target!\n")
    f.write("    return m.fallback_interpret(cs, ip);\n")
    f.write("}\n\n")

    f.write(f"void entry(Machine& m) {{\n")
    f.write(f"    uint16_t cs = 0x{img.entry_cs:04x}u, ip = 0x{img.entry_ip:04x}u;\n")
    f.write("    if (m.resume_from_snapshot) {\n")
    f.write("        cs = m.cpu.cs;\n")
    f.write("        ip = m.cpu.ip;\n")
    f.write("        m.resume_from_snapshot = false;\n")
    f.write("    }\n")
    f.write("    while (!m.cpu.halt_module && !m.quit_requested) {\n")
    f.write("        m.cpu.dispatch_redirect = false;\n")
    f.write("        bool ok = dispatch_entry(m, cs, ip);\n")
    f.write("        if (m.cpu.halt_module || m.quit_requested) break;\n")
    f.write("        if (m.cpu.dispatch_redirect) { cs = m.cpu.cs; ip = m.cpu.ip; continue; }\n")
    f.write("        if (!ok) break;\n")
    f.write("        if (m.cpu.cs == 0x0000u && m.cpu.ip == 0x0000u) break;\n")
    f.write("        cs = m.cpu.cs;\n")
    f.write("        ip = m.cpu.ip;\n")
    f.write("    }\n")
    f.write("}\n\n")

    f.write(f"bool dispatch(Machine& m, uint16_t cs, uint16_t ip) {{\n")
    f.write("    return run_call(m, cs, ip, 0x0000u, 0x0000u);\n")
    f.write("}\n\n")

    f.write(f"ModuleDescriptor descriptor() {{\n")
    f.write(f'    return ModuleDescriptor{{{mod_id}, "{module_name}", "{dat_filename}", false, &entry, &dispatch}};\n')
    f.write("}\n\n")
    f.write(f"}} // namespace orfd::recomp::mod_{module_name.lower()}\n")
    write_if_changed(out_path, buf.getvalue())


def main():
    ap = argparse.ArgumentParser(description="Clean-room 16-bit MZ static recompiler for ORFD")
    ap.add_argument("--input", required=True, help="Path to 16-bit MZ .DAT binary")
    ap.add_argument("--name", required=True, help="Module identifier (e.g. OPENING, ORTITLE)")
    ap.add_argument("--id", type=int, required=True, help="APPARE ctrl[0x1C] module ID")
    ap.add_argument("--dat-name", required=True, help="Runtime .DAT filename (e.g. OPENING.DAT)")
    ap.add_argument("--output", required=True, help="Output .cpp path (must be under .work-data/)")
    ap.add_argument("--hot-output", help="Optional separate .cpp for hot segments (-O2)")
    ap.add_argument("--hot-segs", default="1000", help="Comma-separated hex CS segments for --hot-output (default: 1000)")
    ap.add_argument("--seeds", help="Optional text file of extra cs:ip hex seeds")
    args = ap.parse_args()

    hot_segs = {int(s.strip(), 16) for s in args.hot_segs.split(",") if s.strip()}

    extra_seeds = []
    if args.seeds and os.path.exists(args.seeds):
        for line in open(args.seeds):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split(":")
            if len(parts) == 2:
                extra_seeds.append((int(parts[0], 16), int(parts[1], 16)))

    img = MzImage(args.input)
    insts, entries, undecoded = discover_cfg(img, extra_seeds)
    emit_cpp(args.name, args.id, args.dat_name, img, insts, entries, args.output, args.hot_output, hot_segs)
    print(f"[orfd_recomp] {args.name:10s}: code={img.code_end:6d}B -> lifted {len(insts):5d} insts, "
          f"{len(set(cs for cs, _ in insts)):2d} segs, {len(entries):4d} entries, undecoded={len(undecoded)}")
    if undecoded:
        print(f"   undecoded samples: {undecoded[:8]}")


if __name__ == "__main__":
    main()
