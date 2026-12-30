// Writes x86 code: the few instructions the vertex converter is made of (gfx_xbox.cpp).
#pragma once
#include "../runtime/ctx.h"

namespace rt {

struct X86 {
    enum Reg : u8 { eax, ecx, edx, ebx, esp, ebp, esi, edi };
    u8 *p, *end;
    bool full = false;

    X86(u8* at, u32 size) : p(at), end(at + size - 16) {}
    void b(u8 v) {
        if (p < end) *p++ = v;
        else full = true;
    }
    void d(u32 v) {
        for (int i = 0; i < 4; i++) b(u8(v >> (8 * i)));
    }
    void mem(u8 reg, Reg base, s32 off) {  // [base + off]; not for esp
        const bool small = off >= -128 && off < 128;
        b(u8((small ? 0x40 : 0x80) | reg << 3 | base));
        if (small) b(u8(off));
        else d(u32(off));
    }
    void abs(u8 reg, const volatile void* a) { b(u8(reg << 3 | 5)), d(u32(uintptr_t(a))); }
    void rr(u8 reg, u8 rm) { b(u8(0xC0 | reg << 3 | rm)); }

    void load(Reg r, Reg base, s32 off) { b(0x8B), mem(r, base, off); }
    void store(Reg base, s32 off, Reg r) { b(0x89), mem(r, base, off); }
    void store(Reg base, s32 off, u32 v) { b(0xC7), mem(0, base, off), d(v); }
    void loadU8(Reg r, Reg base, s32 off) { b(0x0F), b(0xB6), mem(r, base, off); }
    void loadS8(Reg r, Reg base, s32 off) { b(0x0F), b(0xBE), mem(r, base, off); }
    void loadU16(Reg r, Reg base, s32 off) { b(0x0F), b(0xB7), mem(r, base, off); }
    void store(void* a, Reg r) { b(0x89), abs(r, a); }
    void add(Reg r, const void* a) { b(0x03), abs(r, a); }
    void imul(Reg r, const void* a) { b(0x0F), b(0xAF), abs(r, a); }
    void bswap(Reg r) { b(0x0F), b(u8(0xC8 + r)); }
    void swap16(Reg r) { b(0x66), b(0xC1), rr(0, r), b(8); }  // the lower half's bytes
    void rol(Reg r, u8 n) { b(0xC1), rr(0, r), b(n); }
    void ror(Reg r, u8 n) { b(0xC1), rr(1, r), b(n); }
    void shl(Reg r, u8 n) { b(0xC1), rr(4, r), b(n); }
    void sar(Reg r, u8 n) { b(0xC1), rr(7, r), b(n); }
    void signed16(Reg r) { b(0x0F), b(0xBF), rr(r, r); }
    void add(Reg r, u32 v) { b(0x81), rr(0, r), d(v); }
    void and_(Reg r, u32 v) { b(0x81), rr(4, r), d(v); }
    void or_(Reg to, u32 v) { b(0x81), rr(1, to), d(v); }
    void or_(Reg to, Reg from) { b(0x09), rr(from, to); }
    void mov(Reg to, Reg from) { b(0x89), rr(from, to); }
    void push(Reg r) { b(u8(0x50 + r)); }
    void pop(Reg r) { b(u8(0x58 + r)); }
    void ret() { b(0xC3); }
    void fromStack(Reg r, u8 off) { b(0x8B), b(u8(0x44 | r << 3)), b(0x24), b(off); }
    void loop(Reg r, const u8* to) {  // r--, back while it is not 0
        b(u8(0x48 + r));
        b(0x0F), b(0x85), d(u32(to - (p + 4)));
    }
    // SSE, one float (a Pentium III has no movd to these registers)
    void ss(u8 op, const void* a) { b(0xF3), b(0x0F), b(op), abs(0, a); }  // xmm0 with [a]
    void movss(const void* a) { ss(0x10, a); }
    void minss(const void* a) { ss(0x5D, a); }
    void maxss(const void* a) { ss(0x5F, a); }
    void mulss(const void* a) { ss(0x59, a); }
    void toInt(Reg r) { b(0xF3), b(0x0F), b(0x2C), rr(r, 0); }
    void toFloat(Reg r) { b(0xF3), b(0x0F), b(0x2A), rr(0, r); }
    void storess(Reg base, s32 off) { b(0xF3), b(0x0F), b(0x11), mem(0, base, off); }
};

}  // namespace rt
