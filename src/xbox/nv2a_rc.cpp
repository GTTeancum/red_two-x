// See nv2a_rc.h.
//
// A TEV stage gives (d + a (1 - c) + b c + bias) * scale, or d minus the middle terms; an NV2A
// combiner stage gives (A B + C D) scaled, color and alpha side by side. Whenever one of the
// three terms is zero (nearly always in practice) one combiner stage does a TEV stage; else a
// first one makes the blend of a and b and a second adds d.
//
// A stage that only moves something into a register takes none: later stages read the source.
// Two more shapes the game uses all the time:
// - Emboss: X + b c (not clamped, up to 2) then minus b' c' is made as (b c - b' c') + X, since a
//   combiner register ends at 1.
// - Shadow maps: a ramp texture gives the fragment's depth in 8 bits, the next stage compares it
//   with the copied depth and adds the light. The NV2A's textures do that comparison themselves
//   (RcProgram::unit[].shadow), without the ramp.
//
// PREV lives in R0, a TEV register a stage writes in R1 or a register that is free (the unused
// color or texture registers), constants in the two factors each combiner stage has.
#include "nv2a_rc.h"

#include <cstring>
#include <utility>

#include "../runtime/runtime.h"

namespace rt::nv {
namespace {

enum : u8 { rZERO = 0, rC0 = 1, rC1 = 2, rFOG = 3, rV0 = 4, rV1 = 5, rT0 = 8, rT1 = 9, rT2 = 10, rT3 = 11, rR0 = 12, rR1 = 13 };
enum : u8 { mID = 0x00, mINV = 0x20, mEXP = 0x40, mHALF = 0x80, mHALFNEG = 0xA0, mSIGNED = 0xC0, mNEG = 0xE0, kAlpha = 0x10 };
constexpr u8 kOne = mINV, kHalf = mHALFNEG, kMinusOne = mEXP, kMinusHalf = mHALF;

struct Arg {
    enum Kind : u8 { Zero, One, Half, Reg, Fac } kind = Zero;
    u8 reg = 0;        // NV register
    bool alpha = false;
    bool sign = false;  // may be negative
    u8 facRgb = 0, facA = 0;
};
bool same(const Arg& x, const Arg& y) {
    return x.kind == y.kind && x.reg == y.reg && x.alpha == y.alpha && x.facRgb == y.facRgb && x.facA == y.facA;
}

struct Half {  // one product pair: A B + C D
    Arg x[4];
    u8 map[4] = {mID, mID, mID, mID};  // applied to x (for constants: chosen in byteOf)
};

struct Gen {
    RcProgram& p;
    Arg val[2][4];           // [alpha][TEV register]: where its value is
    u8 home[4] = {rR0, 0, 0, 0};
    u8 freeRegs[7];
    int freeCount = 0;

    explicit Gen(RcProgram& prog) : p(prog) {
        for (int al = 0; al < 2; al++)
            for (int r = 0; r < 4; r++) {
                Arg& a = val[al][r];
                a.kind = Arg::Fac;
                if (al) a.facA = u8(kFacReg + r), a.alpha = true;
                else a.facRgb = u8(kFacReg + r);
            }
    }

    u8 homeOf(int g) {
        if (!home[g]) {
            if (freeCount) home[g] = freeRegs[--freeCount];
            else p.approximate = true, home[g] = rR1;
        }
        return home[g];
    }

    // a factor of combiner stage s for a color or alpha constant
    u8 factor(int s, u8 src, bool alpha) {
        for (int k = 0; k < 2; k++) {
            u8& f = alpha ? p.fac[s][k].a : p.fac[s][k].rgb;
            if (f == src) return u8(rC0 + k);
        }
        for (int k = 0; k < 2; k++) {
            u8& f = alpha ? p.fac[s][k].a : p.fac[s][k].rgb;
            if (f == kFacNone) {
                f = src;
                return u8(rC0 + k);
            }
        }
        p.approximate = true;
        return rC1;
    }

    u8 byteOf(int s, const Arg& a, u8 map) {
        const u8 al = a.alpha ? kAlpha : 0;
        if (map == mHALFNEG) {  // 0.5 - x
            if (a.kind == Arg::Zero) return kHalf | al;
            if (a.kind == Arg::One) return kMinusHalf | al;
            if (a.kind == Arg::Half) return mID | al;
        }
        switch (a.kind) {
        case Arg::Zero: return map == mINV ? kOne | al : mID | al;
        case Arg::One: return u8((map == mINV ? mID : map == mNEG ? kMinusOne : kOne) | al);
        case Arg::Half: return u8((map == mNEG ? kMinusHalf : kHalf) | al);
        case Arg::Reg: return u8(a.reg | al | map);
        case Arg::Fac: {
            const bool alpha = a.facA != 0;
            const u8 src = alpha ? a.facA : a.facRgb, r = factor(s, src, alpha);
            if (src >= kFacSigned && src < kFacHole) map = mEXP;
            return u8(r | (alpha ? kAlpha : 0) | map);
        }
        }
        return 0;
    }

    void emit(const Half& h, bool alpha, u32 op, u8 dst, bool mux = false) {  // mux: A B or, where R0's alpha is 0.5 or more, C D
        u32 in = 0;
        for (int i = 0; i < 4; i++) {
            Arg x = h.x[i];
            if (alpha && x.kind != Arg::Reg && x.kind != Arg::Fac) x.alpha = true;
            in = (in << 8) | byteOf(p.count, x, h.map[i]);
        }
        const u32 out = (op << 15) | (mux ? 1u << 14 : 0) | (u32(dst) << 8);
        if (alpha) p.alphaIn[p.count] = in, p.alphaOut[p.count] = out;
        else p.colorIn[p.count] = in, p.colorOut[p.count] = out;
    }
    void emitNothing(bool alpha) {
        if (alpha) p.alphaIn[p.count] = 0x10101010, p.alphaOut[p.count] = 0;
        else p.colorIn[p.count] = 0, p.colorOut[p.count] = 0;
    }
    bool room(int stages) {
        if (p.count + stages <= 8) return true;
        p.approximate = true;
        return false;
    }
};

// A TEV stage's words, fields apart
struct Words {
    u8 a, b, c, d, bias, scale, dest;
    bool sub, clamp;
    explicit Words(u32 w, bool alpha) {
        if (alpha) a = (w >> 13) & 7, b = (w >> 10) & 7, c = (w >> 7) & 7, d = (w >> 4) & 7;
        else a = (w >> 12) & 15, b = (w >> 8) & 15, c = (w >> 4) & 15, d = w & 15;
        bias = (w >> 16) & 3, sub = (w >> 18) & 1, clamp = (w >> 19) & 1, scale = (w >> 20) & 3, dest = (w >> 22) & 3;
    }
};
constexpr u32 kAlphaNothing = 0xFFF0;  // alpha inputs all zero, to PREV

// The stages of k that a part of it needs; false: k is not made that way
bool slice(const RcKey& k, u32 part, RcKey& out) {
    int m = k.stages - 1;
    const auto plain = [](const Words& w) { return !w.bias && !w.sub && !w.scale && !w.dest; };
    const Words last(k.color[m], false);
    const bool haze = plain(last) && last.a == 0 && last.b == 14 && last.c == 8 && last.d == 15;
    if (haze) m--;
    out = k;
    out.part = 0;
    if (part == kPaint) {
        out.alpha[k.stages - 1] = 0x08FFF0;
        return true;
    }
    const bool cut = part & kCut;
    part &= ~kCut;
    if (part != kMist && !((part == kBase || part == kGlow) && !haze)) out.fog = 0;
    if (part == kMask) {
        out.color[k.stages - 1] = 0x08FFFF;
        return true;
    }
    if (part & kHaze && !haze) return false;
    const auto take = [&](int to, int from) {
        out.color[to] = k.color[from], out.alpha[to] = k.alpha[from], out.order[to] = k.order[from], out.konst[to] = k.konst[from];
    };
    const auto rest = [&](int n) {
        out.stages = u8(n);
        for (int s = n; s < 16; s++) out.color[s] = out.alpha[s] = 0, out.order[s] = out.konst[s] = 0;
        return true;
    };
    if (part == kUnder || part == kOver) {
        const u32 c = k.color[k.stages - 1], a = k.alpha[k.stages - 1];
        const u32 r = (c & 15) / 2;  // d: the register, a: its alpha, compared for equality with b: zero; c: PREV
        if (k.stages < 3 || !r || c != (0x0F0F00u | (2 * r + 1) << 12 | 2 * r) || (a & 0xFFFFF0) != (0x0F1C00u | r << 13 | r << 4)) return false;
        const u32 want = part == kOver ? r : 0;
        bool need[2][4] = {}, keep[16] = {};
        need[0][want] = need[1][want] = true;
        for (int s = k.stages - 2; s >= 0; s--) {
            const Words x(k.color[s], false), y(k.alpha[s], true);
            const bool color = need[0][x.dest], alpha = need[1][y.dest];
            if (!color && !alpha) continue;
            keep[s] = true;
            if (color) need[0][x.dest] = false;
            if (alpha) need[1][y.dest] = false;
            if (color)
                for (const u8 i : {x.a, x.b, x.c, x.d})
                    if (i < 8) need[i & 1][i >> 1] = true;
            if (alpha)
                for (const u8 i : {y.a, y.b, y.c, y.d})
                    if (i < 4) need[1][i] = true;
        }
        int n = 0;
        for (int s = 0; s < k.stages - 1; s++)
            if (keep[s]) take(n++, s);
        return n && rest(n);
    }
    if (part == kMist) {  // (generate() does the rest)
        out.color[0] = 0x08FFFF, out.alpha[0] = 0x08FFF0, out.order[0] = 0x380;
        return rest(1);
    }
    if (part == kHaze) {  // the haze's color, its alpha the texture
        take(0, k.stages - 1);
        out.color[0] = 0x08FFFE;
        out.alpha[0] = (k.alpha[k.stages - 1] & 0xF) | 0x08FFC0;
        out.intensity |= u8(1u << (k.order[k.stages - 1] & 7));
        return rest(1);
    }
    if (part == (kSurface | kLight)) return m >= 0 && rest(m + 1);
    if (m < 1) return false;
    const Words w(k.color[m], false);
    const bool sum = part & (kBase | kGlow);
    if (sum ? !plain(w) || w.d != 0 : !plain(w) || w.a != 15 || w.d != 15 || !(w.b == 0 || w.c == 0)) return false;
    u8 surface = w.b ? w.b : w.c;
    if (!sum && surface != 2 && surface != 4 && surface != 6) return false;
    {
        // backwards from the register: what it is made of
        bool need[2][4] = {}, keep[16] = {};
        int from = m - 1, factor = -1;
        u8 by = 0;
        if (part & kDetail) {  // surface = something * by
            for (factor = m - 1; factor >= 0 && Words(k.color[factor], false).dest != surface / 2;) factor--;
            if (factor < 1) return false;
            const Words d(k.color[factor], false);
            if (d.bias || d.sub || d.scale || d.a != 15 || d.d != 15) return false;
            by = d.b == surface ? d.c : d.c == surface ? d.b : 15;
            if (by != 8 && by != 2 && by != 4 && by != 6) return false;
        }
        if (part == kBase) {
            need[0][0] = true;
        } else if (part == kGlow) {
            for (const u8 x : {w.a, w.b, w.c})
                if (x < 8) need[x & 1][x >> 1] = true;
        } else if (part & kSurface) {
            need[0][surface / 2] = true;
            if (factor >= 0) from = factor - 1;
        } else {
            need[0][0] = true;
            if (by && by != 8) {
                // (still what it was at the end?)
                for (int s = factor; s < m; s++)
                    if (Words(k.color[s], false).dest == by / 2) return false;
                need[0][by / 2] = true;
            }
        }
        bool finalAlpha = cut;  // (still to be found)
        RcKey w2 = k;
        for (int s = cut ? m : from; s >= 0; s--) {
            const Words c(k.color[s], false), a(k.alpha[s], true);
            const bool color = s <= from && need[0][c.dest], alpha = need[1][a.dest] || (finalAlpha && !a.dest);
            if (!color && !alpha) continue;
            if (alpha && !a.dest) finalAlpha = false;
            keep[s] = true;
            // (nobody reads the other one, but for a color past what this part takes: that stays as it is)
            if (!color) w2.color[s] = 0x08FFF0 | (u32(c.dest) << 22) | (s > from ? c.dest * 2u : 15u);
            if (!alpha) w2.alpha[s] = (k.alpha[s] & 0xF) | 0x08FFF0 | (u32(a.dest) << 22);
            if (color) need[0][c.dest] = false;
            if (alpha) need[1][a.dest] = false;
            if (color)
                for (const u8 x : {c.a, c.b, c.c, c.d})
                    if (x < 8) need[x & 1][x >> 1] = true;
            if (alpha)
                for (const u8 x : {a.a, a.b, a.c, a.d})
                    if (x < 4) need[1][x] = true;
        }
        int n = 0;
        for (int s = 0; s <= m; s++)
            if (keep[s]) out.color[n] = w2.color[s], out.alpha[n] = w2.alpha[s], out.order[n] = k.order[s], out.konst[n++] = k.konst[s];
        if (cut) {
            if (n > 15) return false;
            out.color[n] = 0x08FFF0 | (part == kBase ? 0 : surface), out.alpha[n] = 0x08FF80, out.order[n] = 0x380, out.konst[n] = 0;
            return rest(n + 1);
        }
        if (!n && part != kGlow) return false;
        if (part == kGlow) take(n, m), out.color[n++] |= 15, out.alpha[n - 1] = 0x08FFF0;
        // (the highlights do without the relief of the light: raster + map - the map a little further on)
        for (int s = 0; part == kGlow && s + 1 < n; s++) {
            const Words c(out.color[s], false), d(out.color[s + 1], false);
            if (c.d == 10 && !c.sub && d.sub && d.d == c.dest * 2 && d.b == c.b && d.c == c.c && !((out.order[s] ^ out.order[s + 1]) & 0x47) && c.bias < 3 && d.bias < 3 &&
                (out.alpha[s + 1] & 0xFFF0) == 0xFFF0)
                out.color[s + 1] = 0x08FFFA | (u32(d.dest) << 22);
        }
        if (by && !(part & kSurface)) {
            take(n, by == 8 ? factor : m);
            if (by != 8) out.order[n] = 0x380;
            out.color[n] = 0x08F00F | (u32(by) << 4);
            out.alpha[n++] = 0x08FFF0;
        }
        return rest(n);
    }
}

void generate(RcProgram& p, bool moveConstants) {
    RcKey sliced;
    if (p.key.part) slice(p.key, p.key.part, sliced);
    const RcKey& k = p.key.part ? sliced : p.key;
    p.count = 0;
    p.units = 0;
    p.ras1 = p.approximate = false;
    memset(p.fac, 0, sizeof p.fac);
    memset(p.unit, 0, sizeof p.unit);
    Gen g{p};

    u32 colorWord[16], alphaWord[16];
    u8 shadow[16] = {};
    memcpy(colorWord, k.color, sizeof colorWord);
    memcpy(alphaWord, k.alpha, sizeof alphaWord);

    // is TEV register r (its color or alpha) read from stage s on, before it is written?
    const auto live = [&](int s, int r, bool alpha) {
        for (; s < k.stages; s++) {
            const Words c(colorWord[s], false), a(alphaWord[s], true);
            for (const u8 x : {c.a, c.b, c.c, c.d})
                if (x == 2 * r + (alpha ? 1 : 0)) return true;
            if (alpha)
                for (const u8 x : {a.a, a.b, a.c, a.d})
                    if (x == r) return true;
            if ((alpha ? a.dest : c.dest) == r) return false;
        }
        return r == (alpha ? Words(k.alpha[k.stages - 1], true).dest : Words(k.color[k.stages - 1], false).dest);  // (what the last one writes shows)
    };

    // shadow maps: the comparison becomes a product with the texture's 0 or 1
    for (int s = 1; s < k.stages; s++) {
        const Words c(colorWord[s], false);
        const u16 o = k.order[s];
        if (c.bias != 3 || c.sub || c.a != 8 || c.b != 1 || !(o & 0x40) || !(k.depthMaps >> (o & 7) & 1)) continue;
        int r = s - 1;
        while (r > 0 && Words(alphaWord[r], true).dest != 0) r--;
        const Words ra(alphaWord[r], true);
        if (ra.d != 4 || ra.a != 7 || ra.b != 7 || ra.c != 7 || !(k.order[r] & 0x40)) continue;
        shadow[s] = u8(1 + ((k.order[r] >> 3) & 7));
        colorWord[s] = (u32(c.dest) << 22) | (u32(c.clamp) << 19) | 0xF000 | (u32(c.c) << 8) | 0x80 | c.d;
        alphaWord[r] = (alphaWord[r] & 0xF) | kAlphaNothing;
    }
    // others only ask whether anything was drawn there (255 > the depth's upper 8 bits)
    for (int s = 0; s < k.stages; s++)
        if (!shadow[s] && k.order[s] & 0x40 && k.depthMaps >> (k.order[s] & 7) & 1) shadow[s] = kFarShadow;

    // what nobody reads later
    for (int s = k.stages - 1; s >= 0; s--) {
        const Words c(colorWord[s], false), a(alphaWord[s], true);
        if (!live(s + 1, c.dest, false)) colorWord[s] = (u32(c.dest) << 22) | 0x08FFFF;
        if (!live(s + 1, a.dest, true)) alphaWord[s] = (u32(a.dest) << 22) | 0x080000 | kAlphaNothing | (alphaWord[s] & 0xF);
    }

    // textures: each map and coordinate pair is a unit
    u8 unitOf[16];
    for (int s = 0; s < k.stages; s++) {
        unitOf[s] = 0xFF;
        const u16 o = k.order[s];
        if (((o >> 7) & 7) == 1) p.ras1 = true;
        if (!(o & 0x40)) continue;
        const Words c(colorWord[s], false), a(alphaWord[s], true);
        bool used = false;
        for (const u8 x : {c.a, c.b, c.c, c.d}) used |= x == 8 || x == 9;
        for (const u8 x : {a.a, a.b, a.c, a.d}) used |= x == 4;
        if (!used) continue;
        const u8 map = o & 7, coord = (o >> 3) & 7;
        int u = 0;
        while (u < p.units && (p.unit[u].map != map || p.unit[u].coord != coord || p.unit[u].shadow != shadow[s])) u++;
        if (u == p.units) {
            if (p.units == 4) {
                p.approximate = true;
                continue;
            }
            p.unit[p.units++] = {map, coord, shadow[s]};
        }
        unitOf[s] = u8(u);
    }
    // a transparent texel of a CMPR texture has a color on the GameCube, the mean of its block's two;
    // DXT1 makes it black. The ships' textures keep in the alpha how much a texel shines: their dull
    // spots and lines would be black. They get the texture's mean of such colors.
    for (int u = 0; u < p.units; u++) {
        if (!(p.holes >> p.unit[u].map & 1) || p.unit[u].shadow) continue;
        bool read = false;
        for (int s = 0; s < k.stages; s++) {
            const Words c(colorWord[s], false);
            if (unitOf[s] == u)
                for (const u8 x : {c.a, c.b, c.c, c.d}) read |= x == 8;
        }
        if (!read || !g.room(1)) continue;
        Half h;
        h.x[0].kind = h.x[2].kind = Arg::Reg;
        h.x[0].reg = h.x[2].reg = u8(rT0 + u), h.x[2].alpha = true;
        h.x[1].kind = Arg::One, h.map[2] = mINV;
        h.x[3].kind = Arg::Fac, h.x[3].facRgb = u8(kFacHole + u);
        g.emit(h, false, 0, u8(rT0 + u));
        g.emitNothing(true);
        p.count++;
    }

    // The registers free from stage s on: those no later stage reads any more, a texture's and the
    // second color's included
    const auto findFree = [&](int s) {
        u32 taken = 1u << rR0 | 1u << rV0;
        for (int i = s; i < k.stages; i++) {
            const Words c(colorWord[i], false), a(alphaWord[i], true);
            for (const u8 x : {c.a, c.b, c.c, c.d}) {
                if ((x == 8 || x == 9) && unitOf[i] != 0xFF) taken |= 1u << (rT0 + unitOf[i]);
                if ((x == 10 || x == 11) && ((k.order[i] >> 7) & 7) == 1) taken |= 1u << rV1;
            }
            for (const u8 x : {a.a, a.b, a.c, a.d}) {
                if (x == 4 && unitOf[i] != 0xFF) taken |= 1u << (rT0 + unitOf[i]);
                if (x == 5 && ((k.order[i] >> 7) & 7) == 1) taken |= 1u << rV1;
            }
        }
        for (int r = 0; r < 4; r++) {
            const bool reads[2] = {live(s, r, false), live(s, r, true)};
            if (r && !reads[0] && !reads[1]) g.home[r] = 0;
            if (g.home[r]) taken |= 1u << g.home[r];
            for (int al = 0; al < 2; al++)
                if (reads[al] && g.val[al][r].kind == Arg::Reg) taken |= 1u << g.val[al][r].reg;
        }
        g.freeCount = 0;
        for (const u8 r : {rT0, rT1, rT2, rT3, rV1, rR1})
            if (!(taken >> r & 1)) g.freeRegs[g.freeCount++] = r;
    };

    // the inputs of stage s
    const auto tex = [&](int s, bool alpha) {
        const u8* swapTex = k.swap[(k.alpha[s] >> 2) & 3];
        Arg a;
        if (unitOf[s] == 0xFF) {
            a.kind = Arg::One;  // (no texture: GX gives white)
            return a;
        }
        a.kind = Arg::Reg;
        a.reg = u8(rT0 + unitOf[s]);
        a.alpha = alpha ? swapTex[3] == 3 : (swapTex[0] == 3 && swapTex[1] == 3 && swapTex[2] == 3);
        if (shadow[s] || k.intensity >> (k.order[s] & 7) & 1) a.alpha = false;  // (all four are the same)
        return a;
    };
    const auto rasc = [&](int s, bool alpha) {
        const u8* swapRas = k.swap[k.alpha[s] & 3];
        const u8 ras = (k.order[s] >> 7) & 7;
        Arg a;
        if (ras > 1) return a;  // zero (and the bump alphas, which are not modelled)
        a.kind = Arg::Reg;
        a.reg = u8(rV0 + ras);
        a.alpha = alpha ? swapRas[3] == 3 : (swapRas[0] == 3 && swapRas[1] == 3 && swapRas[2] == 3);
        return a;
    };
    const auto konst = [&](u8 sel, bool alpha) {
        Arg a;
        if (sel == 0) a.kind = Arg::One;
        else if (sel == 4) a.kind = Arg::Half;
        else {
            a.kind = Arg::Fac;
            if (alpha) a.facA = u8(kFacKonst + sel), a.alpha = true;
            else a.facRgb = u8(kFacKonst + sel);
        }
        return a;
    };
    const auto colorArg = [&](int s, u32 v) {
        Arg a;
        if (v < 8) return g.val[v & 1][v >> 1];
        switch (v) {
        case 8: return tex(s, false);
        case 9: return tex(s, true);
        case 10: return rasc(s, false);
        case 11: return rasc(s, true);
        case 12: a.kind = Arg::One; return a;
        case 13: a.kind = Arg::Half; return a;
        case 14: return konst(k.konst[s] & 31, false);
        default: return a;
        }
    };
    const auto alphaArg = [&](int s, u32 v) {
        if (v < 4) return g.val[1][v];
        switch (v) {
        case 4: return tex(s, true);
        case 5: return rasc(s, true);
        case 6: return konst((k.konst[s] >> 5) & 31, true);
        default: return Arg{};
        }
    };
    // d alone has a sign (a, b and c are the registers' low 8 bits)
    const auto signedD = [&](Arg& d) {
        if (d.kind != Arg::Fac) return false;
        const bool fromAlpha = d.facA != 0;
        u8& f = fromAlpha ? d.facA : d.facRgb;
        if (f < kFacReg || f >= kFacReg + 4 || !(k.negative >> (f - kFacReg + (fromAlpha ? 4 : 0)) & 1)) return false;
        f = u8(f - kFacReg + kFacSigned);
        return true;
    };
    const auto inRegister = [](u8 reg, bool alpha, bool sign) {
        Arg a;
        a.kind = Arg::Reg;
        a.reg = reg;
        a.alpha = alpha;
        a.sign = sign;
        return a;
    };
    static const u32 kScale[4] = {0, 2, 4, 6};

    int lastReg = 0;
    for (int s = 0; s < k.stages; s++) {
        findFree(s);
        // emboss: this stage and the next
        if (s + 1 < k.stages) {
            const Words c0(colorWord[s], false), c1(colorWord[s + 1], false);
            // (their alpha is zero, or PREV's as it was)
            const auto idle = [&](u32 w) { return (w & 0xFFF0) == kAlphaNothing || (w & 0xC3FFF0) == 0xFF80; };
            const bool noAlpha = idle(alphaWord[s]) && idle(alphaWord[s + 1]);
            if (noAlpha && !c0.clamp && !c0.sub && !c0.bias && !c0.scale && c0.a == 15 && c0.b != 15 && c0.c != 15 && c0.d != 15 && c1.sub && !c1.bias &&
                c1.a == 15 && c1.b != 15 && c1.c != 15 && c1.d == 2 * c0.dest && c1.b != c1.d && c1.c != c1.d &&
                (c1.dest == c0.dest || !live(s + 2, c0.dest, false)) && g.freeCount) {
                Arg d = colorArg(s, c0.d);
                if (!signedD(d) && !d.sign && g.room(2)) {
                    Half h;
                    h.x[0] = colorArg(s, c0.b), h.x[1] = colorArg(s, c0.c);
                    h.x[2] = colorArg(s + 1, c1.b), h.x[3] = colorArg(s + 1, c1.c);
                    h.map[2] = mNEG;
                    const u8 temp = g.freeRegs[g.freeCount - 1];
                    g.emit(h, false, 0, temp);
                    g.emitNothing(true);
                    p.count++;
                    Half e;
                    e.x[0] = inRegister(temp, false, true), e.x[1].kind = Arg::One, e.map[0] = mSIGNED;
                    e.x[2] = d, e.x[3].kind = Arg::One;
                    g.emit(e, false, kScale[c1.scale], g.homeOf(c1.dest));
                    g.emitNothing(true);
                    p.count++;
                    g.val[0][c1.dest] = inRegister(g.homeOf(c1.dest), false, !c1.clamp);
                    for (const u32 w : {alphaWord[s], alphaWord[s + 1]})
                        if ((w & 0xFFF0) == kAlphaNothing) g.val[1][Words(w, true).dest] = Arg{};
                    lastReg = c1.dest;
                    s++;
                    continue;
                }
            }
        }

        // a comparison needs R0's alpha
        const bool compares = Words(colorWord[s], false).bias == 3 || Words(alphaWord[s], true).bias == 3;
        if (compares && g.val[1][0].kind == Arg::Reg && g.val[1][0].reg == rR0 && live(s, 0, true)) {
            if (g.freeCount > 1 && g.room(1)) {
                const u8 to = g.freeRegs[g.freeCount - 2];
                Half h;
                h.x[0] = g.val[1][0], h.map[0] = g.val[1][0].sign ? mSIGNED : mID, h.x[1].kind = Arg::One;
                g.emitNothing(false);
                g.emit(h, true, 0, to);
                p.count++;
                g.val[1][0].reg = to;
            } else {
                p.approximate = true;
            }
        }

        struct Side {
            Half first, second;
            bool two = false, move = false;
            Arg moved;
            u32 op = 0;    // the output's scale and bias
            u8 dest = 0;   // TEV register
            bool sign = false;
        } side[2];
        for (int al = 0; al < 2; al++) {
            Words w(al ? alphaWord[s] : colorWord[s], al);
            Arg a, b, c, d;
            if (al) a = alphaArg(s, w.a), b = alphaArg(s, w.b), c = alphaArg(s, w.c), d = alphaArg(s, w.d);
            else a = colorArg(s, w.a), b = colorArg(s, w.b), c = colorArg(s, w.c), d = colorArg(s, w.d);
            const bool signedConst = signedD(d);
            Side& o = side[al];
            o.dest = w.dest;
            if (w.bias == 3) {  // a comparison: d + (a > b ? c : 0)
                if (w.sub || w.scale == 1 || w.scale == 2) p.approximate = true;  // (equal; two or three bytes)
                if (!g.freeCount || !g.room(2)) {
                    p.approximate = true;
                } else {
                    const u8 temp = g.freeRegs[g.freeCount - 1];
                    Half h;
                    h.x[0] = a, h.x[1].kind = Arg::One;
                    h.x[2] = b, h.x[3].kind = Arg::One, h.map[2] = mHALFNEG;
                    // (one is not more than one; what is looked up in a shadow map is 0 or 1: 1 - b)
                    if (shadow[s] && a.kind == Arg::One) h.x[1].kind = Arg::Half;
                    g.emitNothing(false);
                    g.emit(h, true, 0, rR0);
                    p.count++;
                    Half m;
                    m.x[2] = c, m.x[3].kind = Arg::One;
                    g.emitNothing(!al);
                    g.emit(m, al, 0, temp, true);
                    p.count++;
                    c = inRegister(temp, al, false);
                }
                w.bias = w.scale = 0;
                w.sub = false;
                a = c;
                b = c = Arg{};
            }
            struct Term {
                Arg x, y;
                u8 mx, my;
            } t[4];
            int terms = 0;
            const u8 plus = w.sub ? mNEG : mID;
            if (same(a, b)) {
                if (a.kind != Arg::Zero) t[terms++] = {a, Arg{Arg::One}, plus, mID};
            } else {
                if (a.kind != Arg::Zero && c.kind != Arg::One) t[terms++] = {a, c, plus, mINV};
                if (b.kind != Arg::Zero && c.kind != Arg::Zero) t[terms++] = {b, c, plus, mID};
            }
            for (int i = 0; i < terms; i++)  // 1 x is x 1: perhaps no more than a move
                if (t[i].x.kind == Arg::One && t[i].my == mID) std::swap(t[i].x, t[i].y);
            const int blend = terms;
            if (d.kind != Arg::Zero) t[terms++] = {d, Arg{Arg::One}, u8(d.sign ? mSIGNED : mID), mID};
            if (w.bias == 1) t[terms++] = {Arg{Arg::Half}, Arg{Arg::One}, mID, mID};
            o.op = kScale[w.scale];
            if (w.bias == 2) o.op = w.scale == 1 ? 3 : w.scale == 0 ? 1 : o.op;
            o.sign = !w.clamp && (w.sub || w.bias == 2 || d.sign || signedConst);
            // nothing but a move?
            if (!w.bias && !w.scale && terms <= 1) {
                const Term& x = t[0];
                const bool whole = !terms || (x.mx == mID && ((x.y.kind == Arg::One && x.my == mID) || (x.y.kind == Arg::Zero && x.my == mINV)));
                bool stays = true;  // what is read will not be written later
                if (terms && x.x.kind == Arg::Reg) {
                    stays = x.x.reg == rV0 || (x.x.reg == rV1 && p.ras1) || (x.x.reg >= rT0 && x.x.reg < rT0 + p.units);
                    const Arg& now = g.val[al][o.dest];
                    if (now.kind == Arg::Reg && same(now, x.x) && !x.x.sign) stays = true;  // onto itself
                } else if (terms && x.x.kind == Arg::Fac) {
                    stays = moveConstants && !signedConst;
                }
                if (whole && stays) {
                    o.move = true;
                    o.moved = terms ? x.x : Arg{};
                    continue;
                }
            }
            const auto fill = [](Half& h, const Term& x, int at) {
                h.x[at] = x.x, h.x[at + 1] = x.y;
                h.map[at] = x.mx, h.map[at + 1] = x.my;
            };
            // (x - 0.5) 4 has no output mapping: an input takes the -0.5, or a term does
            if (w.bias == 2 && w.scale > 1) {
                int i = 0;
                while (i < terms && (t[i].mx != mID || t[i].y.kind != Arg::One || t[i].my != mID || (t[i].x.kind != Arg::Reg && t[i].x.kind != Arg::Fac) ||
                                     (t[i].x.kind == Arg::Fac && signedConst)))
                    i++;
                if (i < terms) t[i].mx = mHALF;
                else t[terms++] = {Arg{Arg::Half}, Arg{Arg::One}, mNEG, mID};
            }
            if (terms <= 2) {
                for (int i = 0; i < terms; i++) fill(o.second, t[i], 2 * i);
            } else {
                o.two = true;
                for (int i = 0; i < blend && i < 2; i++) {
                    t[i].mx = mID;
                    fill(o.first, t[i], 2 * i);
                }
                if (blend) {
                    // (the blend comes back from a temporary, below; then d, or the bias)
                    if (blend < terms) fill(o.second, t[blend], 2);
                    if (terms - blend > 1) p.approximate = true;
                    o.second.map[0] = plus;
                } else {  // d and the biases
                    fill(o.first, t[0], 0), fill(o.first, t[1], 2);
                    fill(o.second, t[2], 2);
                    o.second.map[0] = mSIGNED;
                }
            }
        }

        const bool two = side[0].two || side[1].two, none = side[0].move && side[1].move;
        if (!none) {
            if (!g.room(two ? 2 : 1)) break;
            if (two) {
                // a register for the blend: a free one, or the destination when nothing reads it now
                const int which = side[0].two ? 0 : 1;
                u8 temp = g.freeCount ? g.freeRegs[g.freeCount - 1] : g.homeOf(side[which].dest);
                if (!g.freeCount && side[which].second.x[2].kind == Arg::Reg && side[which].second.x[2].reg == temp) p.approximate = true;
                for (int al = 0; al < 2; al++) {
                    if (side[al].two) {
                        g.emit(side[al].first, al, 0, temp);
                        side[al].second.x[0] = inRegister(temp, al, false);
                        side[al].second.x[1] = Arg{Arg::One};
                        side[al].second.map[1] = mID;
                    } else {
                        g.emitNothing(al);
                    }
                }
                p.count++;
            }
            for (int al = 0; al < 2; al++) {
                if (side[al].move) g.emitNothing(al);
                else g.emit(side[al].second, al, side[al].op, g.homeOf(side[al].dest));
            }
            p.count++;
        }
        for (int al = 0; al < 2; al++) {
            const Side& o = side[al];
            g.val[al][o.dest] = o.move ? o.moved : inRegister(g.homeOf(o.dest), al, o.sign);
        }
        lastReg = side[0].dest;
    }
    // The final combiner takes a register as it is; anything else is brought to R0 first
    const Arg &outC = g.val[0][lastReg], &outA = g.val[1][lastReg];
    const bool readyC = outC.kind == Arg::Reg, readyA = outA.kind == Arg::Reg;
    u8 fromC = u8(outC.reg | (outC.alpha ? kAlpha : 0)), fromA = u8(outA.reg | (outA.alpha ? kAlpha : 0));
    if (!readyC || !readyA || !p.count) {
        // (R0's color and alpha are apart: the one that stays may be there already)
        if (g.room(1)) {
            Half h;
            h.x[1].kind = Arg::One;
            if (readyC) g.emitNothing(false);
            else h.x[0] = outC, g.emit(h, false, 0, rR0), fromC = rR0;
            if (readyA) g.emitNothing(true);
            else h.x[0] = outA, g.emit(h, true, 0, rR0), fromA = rR0 | kAlpha;
            p.count++;
        }
    }
    // final combiner: A B + (1 - A) C + D, alpha from G
    p.fog = k.fog;
    if (k.fog) p.final0 = (u32(rFOG | kAlpha) << 24) | (u32(fromC) << 16) | (u32(p.key.part == kGlow ? rZERO : rFOG) << 8);
    else p.final0 = fromC;
    p.final1 = (u32(fromA) << 8) | 0x80;
    if (p.key.part == kMist) p.final0 = rFOG, p.final1 = (u32(rFOG | kAlpha) << 8) | 0x80;  // (alpha: what is left of what is there)
}

}  // namespace

namespace {
bool whole(RcProgram& p, u8 holes) {
    p.holes = holes;
    generate(p, true);
    if (p.approximate) generate(p, false);  // (constants read where they are can be too many for a stage)
    p.reads = 0;
    const auto look = [&](u32 in) {
        for (; in; in >>= 8)
            if ((in & 15) == rV0) p.reads |= 1;
            else if ((in & 15) == rV1) p.reads |= 2;
    };
    for (int i = 0; i < p.count; i++) look(p.colorIn[i]), look(p.alphaIn[i]);
    look(p.final0), look(p.final1);
    return !p.approximate;
}

// how a setup that does not fit can be drawn in several passes
void split(RcProgram& p, u8 holes) {
    p.passes = 0;
    p.masks = p.cuts = p.stacks = false;
    memset(p.parts, 0, sizeof p.parts);
    static const u8 ways[][4] = {{kSurface | kLight, kHaze}, {kSurface, kLight}, {kSurface | kDetail, kLight | kDetail},
                                 {kSurface, kLight, kHaze}, {kSurface | kDetail, kLight | kDetail, kHaze},
                                 {kBase, kGlow}, {kBase, kGlow, kHaze}};
    Words last(p.key.color[p.key.stages - 1], false);
    const bool haze = last.a == 0 && last.b == 14;
    static RcProgram t;
    const auto fitsAs = [&](u16 part) {
        RcKey k;
        memset(&t, 0, sizeof t);
        t.key = p.key;
        t.key.part = part;
        if (!slice(p.key, part, k)) return false;
        return whole(t, holes);
    };
    if (fitsAs(kUnder) && fitsAs(kOver)) {
        p.stacks = true;
        return;
    }
    if (fitsAs(kPaint)) {  // (what is not blended does without the alpha)
        p.passes = 1;
        p.parts[0] = kPaint;
        p.masks = fitsAs(kMask);
        return;
    }
    for (const auto& way : ways) {
        int n = 0;
        bool fits = (way[1] == kHaze || way[2] == kHaze) == haze;
        for (; fits && n < 3 && way[n]; n++) fits = fitsAs(way[n]);
        if (!fits) continue;
        for (int i = 0; i < 3; i++) p.parts[i] = way[i];
        p.cuts = fitsAs(way[0] | kCut);
        const bool sum = way[1] == kGlow && !haze;
        if (sum) p.masks = fitsAs(kMask);
        if (p.key.fog && !sum) p.parts[n++] = kMist;
        p.passes = u8(n);
        return;
    }
}
}  // namespace

void rcGenerate(RcProgram& p) {
    const u8 holes = p.key.holes;
    p.passes = 0;
    p.masks = p.cuts = p.stacks = false;
    memset(p.parts, 0, sizeof p.parts);
    if (whole(p, holes)) return;
    if (p.key.part) {
        if (holes) whole(p, 0);
        return;
    }
    // (the color of transparent texels costs a stage: worth another pass, but not doing without the rest)
    if (holes) {
        split(p, holes);
        if (whole(p, 0) || p.passes || p.stacks) return;
    }
    split(p, 0);
}

}  // namespace rt::nv
