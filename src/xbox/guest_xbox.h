// For engine functions written anew: the game's memory, functions and stack
#pragma once
#include "ctx.h"
#include "runtime.h"
#include "table.h"

namespace rt {

inline void call(Ctx& c, u32 fn) { lookupFn(fn)(c); }
template <class... A> u32 call(Ctx& c, u32 fn, A... args) {
    u32 r = 3;
    ((c.r[r++] = u32(args)), ...);
    call(c, fn);
    return c.r[3];
}
inline const u8* at(u32 a) { return g_base + a; }
// (all this reads lies in plain memory: no look at what kind of address it is)
inline u32 get32(u32 a) { return __builtin_bswap32(*reinterpret_cast<const u32*>(g_base + a)); }
inline u32 get16(u32 a) { return __builtin_bswap16(*reinterpret_cast<const u16*>(g_base + a)); }
inline u32 get8(u32 a) { return g_base[a]; }
inline float getf(u32 a) { return bflt(get32(a)); }
inline void put32(u32 a, u32 v) { *reinterpret_cast<u32*>(g_base + a) = __builtin_bswap32(v); }
inline void putf(u32 a, float v) { put32(a, fbits(v)); }

inline s32 gets16(u32 a) { return s16(get16(a)); }
inline void putArg(Ctx& c, int k, double v) { c.f[k] = v, c.ps1[k] = v; }

struct Frame {  // a stack frame of the game's for as long as it lives; "bytes" of it, from room() on, are the caller's
    Ctx& c;
    u32 sp;
    explicit Frame(Ctx& c, u32 bytes = 0x20) : c(c), sp(c.r[1]) { c.r[1] = sp - ((bytes + 0x20 + 15) & ~15u), put32(c.r[1], sp); }
    ~Frame() { c.r[1] = sp; }
    Frame(const Frame&) = delete;
    u32 room() const { return c.r[1] + 0x20; }  // (what lies before it: arguments beyond the registers)
};

}  // namespace rt
