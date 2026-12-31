// See nv2a_vp.h. Encoding: XEMU's vsh-prog.c and nxdk's vp20compiler describe the same fields.
#include "nv2a_vp.h"

#include <cstring>

#include "../runtime/runtime.h"

namespace rt::nv {
namespace {

enum Mac { NOP, MOV, MUL, ADD, MAD, DP3, DPH, DP4, DST, MIN, MAX, SLT, SGE, ARL };
enum Ilu { iNOP, iMOV, iRCP, iRCC, iRSQ, iEXP, iLOG, iLIT };
enum Out { oPos = 0, oD0 = 3, oD1 = 4, oFog = 5, oPts = 6, oB0 = 7, oB1 = 8, oT0 = 9 };
enum Mask { X = 8, Y = 4, Z = 2, W = 1, XY = 12, XYZ = 14, ZW = 3, XYZW = 15 };

struct Src {
    u8 mux;  // 1 temporary, 2 vertex attribute, 3 constant
    u8 reg;
    u8 swz = 0x1B;  // xyzw, two bits each from the top
    bool neg = false, rel = false, used = true;
};
constexpr u8 swizzleOf(const char* s) {
    u8 v = 0;
    char last = 'x';
    for (int i = 0; i < 4; i++) {
        if (*s) last = *s++;
        v = u8(v << 2 | (last == 'x' ? 0 : last == 'y' ? 1 : last == 'z' ? 2 : 3));
    }
    return v;
}
Src r(u32 n, const char* s = "xyzw") { return {1, u8(n), swizzleOf(s)}; }
Src v(u32 n, const char* s = "xyzw") { return {2, u8(n), swizzleOf(s)}; }
Src c(u32 n, const char* s = "xyzw") { return {3, u8(n), swizzleOf(s)}; }
Src cA(u32 n) { return {3, u8(n), 0x1B, false, true}; }  // relative to the address register
Src operator-(Src s) {
    s.neg = !s.neg;
    return s;
}

struct Asm {
    u32* code;
    int n = 0;
    static constexpr int kMax = 136;

    void put(u32 mac, u32 ilu, Src a, Src b, Src cc, u32 tMask, u32 tReg, u32 oMask, u32 oReg) {
        if (n >= kMax) return;
        u32 k = 0, at = 0, rel = 0;
        for (const Src* s : {&a, &b, &cc}) {
            if (s->mux == 3) k = s->reg, rel |= s->rel;
            if (s->mux == 2 && s->used) at = s->reg;
        }
        const auto R = [](const Src& s) { return s.mux == 1 ? u32(s.reg) : 0u; };
        u32* d = code + 4 * n++;
        d[0] = 0;
        d[1] = (ilu << 25) | (mac << 21) | (k << 13) | (at << 9) | (u32(a.neg) << 8) | a.swz;
        d[2] = (R(a) << 28) | (u32(a.mux) << 26) | (u32(b.neg) << 25) | (u32(b.swz) << 17) | (R(b) << 13) | (u32(b.mux) << 11) |
               (u32(cc.neg) << 10) | (u32(cc.swz) << 2) | (R(cc) >> 2);
        const u32 tm = mac && mac != ARL ? tMask : 0, im = ilu ? tMask : 0;
        d[3] = ((R(cc) & 3) << 30) | (u32(cc.mux) << 28) | (tm << 24) | ((tMask ? tReg : 7u) << 20) | (im << 16) | (oMask << 12) |
               (1u << 11) | ((oMask ? oReg : 0xFFu) << 3) | ((ilu ? 1u : 0u) << 2) | (rel << 1);
    }
    static constexpr Src none{2, 0, 0x1B, false, false, false};
    // to a temporary
    void op(Mac m, u32 mask, u32 reg, Src a, Src b = none) {
        if (m == ADD) put(m, 0, a, none, b, mask, reg, 0, 0);
        else put(m, 0, a, b, none, mask, reg, 0, 0);
    }
    void mad(u32 mask, u32 reg, Src a, Src b, Src cc) { put(MAD, 0, a, b, cc, mask, reg, 0, 0); }
    // to an output (and, with tMask, to a temporary too)
    void out(Mac m, u32 mask, u32 oreg, Src a, Src b = none, u32 tMask = 0, u32 tReg = 0) {
        if (m == ADD) put(m, 0, a, none, b, tMask, tReg, mask, oreg);
        else put(m, 0, a, b, none, tMask, tReg, mask, oreg);
    }
    void ilu(Ilu i, u32 mask, u32 reg, Src s) { put(0, i, none, none, s, mask, reg, 0, 0); }
    void arl(Src s) { put(ARL, 0, s, none, none, 0, 0, 0, 0); }
    int finish() {
        if (n) code[4 * n - 1] |= 1;
        return n;
    }
};

// Temporaries: R0 position in eye space, R1 normal in eye space, R2 position in the model,
// R3 clip, R4 scalars, R5..R7 a light, R8 color 0, R9 color 1, R10 texture coordinate, R11 source
void light(Asm& a, const VpKey& k, u32 i, u16 ctl, u32 mask, u32 acc) {
    const u32 L = kCLight + 5 * i;
    const u32 diff = (ctl >> 7) & 3;
    const bool attn = (ctl >> 10) & 1 && (ctl >> 9) & 1;  // (specular attenuation is not modelled)
    const bool angle = attn && !(k.lightFlags[i] & 1), dist = attn && !(k.lightFlags[i] & 2);
    if (diff || angle || dist) {
        a.op(ADD, XYZ, 5, c(L), -r(0));
        a.op(DP3, W, 5, r(5), r(5));     // d2
        a.ilu(iRSQ, X, 4, r(5, "wwww"));  // 1 / d
        a.op(MUL, XYZ, 5, r(5), r(4, "xxxx"));
    }
    bool one = true;  // the factor in R6.x is still 1
    if (diff) {
        a.op(DP3, X, 6, r(5), r(1));
        if (diff == 2) a.op(MAX, X, 6, r(6), c(kCOne, "xxxx"));
        one = false;
    }
    if (angle) {
        a.op(MOV, XYZW, 7, c(kCOne, "yyyy"));
        a.op(DP3, Y, 7, r(5), c(L + 1));
        a.op(MAX, Y, 7, r(7), c(kCOne, "xxxx"));
        a.op(MUL, Z, 7, r(7, "yyyy"), r(7, "yyyy"));
        a.op(DP3, X, 7, r(7), c(L + 3));
        a.op(MAX, X, 7, r(7), c(kCOne, "xxxx"));
        if (one) a.op(MOV, X, 6, r(7));
        else a.op(MUL, X, 6, r(6), r(7));
        one = false;
    }
    if (dist) {
        a.op(MOV, X, 7, c(kCOne, "yyyy"));
        a.op(MUL, Y, 7, r(5, "wwww"), r(4, "xxxx"));  // d
        a.op(MOV, Z, 7, r(5, "wwww"));
        a.op(DP3, W, 7, r(7), c(L + 4));
        a.ilu(iRCP, X, 7, r(7, "wwww"));
        if (one) a.op(MOV, X, 6, r(7));
        else a.op(MUL, X, 6, r(6), r(7));
        one = false;
    }
    if (one) a.op(ADD, mask, acc, r(acc), c(L + 2));
    else a.mad(mask, acc, r(6, "xxxx"), c(L + 2), r(acc));
}

// one control register's worth of a channel into temporary acc (mask: the components it gives)
void channel(Asm& a, const VpKey& k, u32 ch, u16 ctl, u32 mask, u32 acc) {
    const bool vtx = k.colors >> ch & 1;
    const Src mat = (ctl & 1) && vtx ? v(3 + ch) : (ctl & 1) ? c(kCOne, "yyyy") : c(kCMat + ch);
    if (!(ctl & 2)) {
        a.op(MOV, mask, acc, mat);
        return;
    }
    a.op(MOV, mask, acc, (ctl & 0x40) && vtx ? v(3 + ch) : (ctl & 0x40) ? c(kCOne, "yyyy") : c(kCAmb + ch));
    const u32 lights = ((ctl >> 2) & 15) | (((ctl >> 11) & 15) << 4);
    for (u32 i = 0; i < 8; i++)
        if (lights >> i & 1 && a.n < Asm::kMax - 40) light(a, k, i, ctl, mask, acc);
    a.op(MAX, mask, acc, r(acc), c(kCOne, "xxxx"));
    a.op(MIN, mask, acc, r(acc), c(kCOne, "yyyy"));
    a.op(MUL, mask, acc, r(acc), mat);
}

}  // namespace

void vpGenerate(VpProgram& p) {
    const VpKey& k = p.key;
    Asm a{p.code};
    // position
    if (k.mtxIdx) a.arl(k.posShort ? v(0, "wwww") : v(1, "xxxx"));
    else a.arl(c(kCMisc, "yyyy"));
    a.op(MUL, XYZ, 2, v(0), c(kCMisc, "xxxx"));
    a.op(DPH, X, 0, r(2), cA(kCMtx));
    a.op(DPH, Y, 0, r(2), cA(kCMtx + 1));
    a.op(DPH, Z, 0, r(2), cA(kCMtx + 2));
    a.op(DPH, X, 3, r(0), c(kCProj));
    a.op(DPH, Y, 3, r(0), c(kCProj + 1));
    a.op(DPH, Z, 3, r(0), c(kCProj + 2));
    a.out(DPH, W, oPos, r(0), c(kCProj + 3), W, 3);
    a.ilu(iRCC, X, 4, r(3, "wwww"));
    a.put(MAD, 0, r(3), r(4, "xxxx"), c(kCScreen), 0, 0, XYZ, oPos);
    if (k.fog) {
        a.op(MUL, X, 4, r(3, "wwww"), c(kCFog));
        a.out(ADD, X, oFog, r(4), c(kCFog, "yyyy"));
    }
    // colors
    bool lit = false;
    for (u32 i = 0; i < k.numChans; i++) lit |= !(k.unread >> i & 1) && ((k.chan[i] | k.chan[2 + i]) & 2) != 0;
    if (lit && k.normal) {
        a.op(DP3, X, 1, v(2), cA(kCNrm));
        a.op(DP3, Y, 1, v(2), cA(kCNrm + 1));
        a.op(DP3, Z, 1, v(2), cA(kCNrm + 2));
        a.op(DP3, W, 1, r(1), r(1));
        a.ilu(iRSQ, X, 4, r(1, "wwww"));
        a.op(MUL, XYZ, 1, r(1), r(4, "xxxx"));
    } else if (lit) {
        a.op(MOV, XYZ, 1, c(kCOne, "xxyx"));
    }
    for (u32 i = 0; i < 2; i++) {
        if (k.unread >> i & 1) continue;
        if (i >= k.numChans) {
            if (i == 0) {
                if (k.colors & 1) a.out(MOV, XYZW, oD0, v(3), Asm::none, XYZW, 8);
                else a.out(MOV, XYZW, oD0, c(kCOne, "yyyy"), Asm::none, XYZW, 8);
            }
            continue;
        }
        const u32 acc = 8 + i;
        if (k.chan[i] == k.chan[2 + i]) {
            channel(a, k, i, k.chan[i], XYZW, acc);
        } else {
            channel(a, k, i, k.chan[i], XYZ, acc);
            channel(a, k, i, k.chan[2 + i], W, acc);
        }
        a.out(MOV, XYZW, oD0 + i, r(acc));
    }
    // texture coordinates
    for (u32 u = 0; u < k.numUnits; u++) {
        const VpKey::Unit& t = k.unit[u];
        const u32 o = oT0 + u;
        if (t.type == 2 || t.type == 3) {
            if (t.scaled) a.out(MUL, XY, o, r(8 + t.type - 2), c(kCUnit + u));
            else a.out(MOV, XY, o, r(8 + t.type - 2));
            a.out(MOV, ZW, o, c(kCOne, "xxxy"));
            continue;
        }
        const u32 inComp = t.in;
        static const char* const comp[4] = {"xxxx", "yyyy", "zzzz", "wwww"};
        if (t.type == 4 && t.src >= 5 && !(k.shadow >> u & 1)) {  // the coordinate as it is (its scale is in the unit's)
            a.out(MUL, XY, o, v(9 + t.in), c(kCUnit + u));
            a.out(MOV, ZW, o, c(kCOne, "xxxy"));
            continue;
        }
        Src src = r(2);
        if (t.src == 1) src = v(2);
        else if (t.src >= 5) {
            a.op(MUL, XY, 11, v(9 + t.in), c(kCTexIn, comp[inComp]));
            a.op(MOV, ZW, 11, c(kCOne, "yyyy"));
            src = r(11);
        } else if (t.src == 0 && !t.abc1) {
            a.op(MOV, XY, 11, r(2));
            a.op(MOV, ZW, 11, c(kCOne, "yyyy"));
            src = r(11);
        }
        if (k.texMtxIdx >> u & 1) a.arl(v(15, comp[u]));
        else a.arl(c(kCUnit + u, "zzzz"));
        const bool shadow = k.shadow >> u & 1;
        const bool direct = !t.post && !t.scaled && !shadow;
        if (direct) {
            a.out(DPH, X, o, src, cA(kCMtx));
            a.out(DPH, Y, o, src, cA(kCMtx + 1));
            if (t.proj) {
                a.out(DPH, W, o, src, cA(kCMtx + 2));
                a.out(MOV, Z, o, c(kCOne, "xxxx"));
            } else {
                a.out(MOV, ZW, o, c(kCOne, "xxxy"));
            }
            continue;
        }
        a.op(DPH, X, 10, src, cA(kCMtx));
        a.op(DPH, Y, 10, src, cA(kCMtx + 1));
        if (t.proj) a.op(DPH, Z, 10, src, cA(kCMtx + 2));
        else a.op(MOV, Z, 10, c(kCOne, "yyyy"));
        if (t.post) {
            a.op(DPH, X, 11, r(10), c(kCPost + 3 * u));
            a.op(DPH, Y, 11, r(10), c(kCPost + 3 * u + 1));
            a.op(DPH, Z, 11, r(10), c(kCPost + 3 * u + 2));
            a.out(MUL, XY, o, r(11), c(kCUnit + u));
            a.out(MOV, W, o, r(11, "zzzz"));
        } else {
            a.out(MUL, XY, o, r(10), c(kCUnit + u));
            a.out(MOV, W, o, r(10, "zzzz"));
        }
        if (!shadow) {
            a.out(MOV, Z, o, c(kCOne, "xxxx"));
            continue;
        }
        // the depth to compare the shadow map with: another coordinate's s, times w
        const VpKey::Unit& e = k.depth[u];
        const u32 q = t.post ? 11 : 10;
        a.op(MOV, W, 10, r(q, "zzzz"));
        if (e.src == kVpFar) {
            a.out(MUL, Z, o, c(kCShadow + u, "zzzz"), r(10, "wwww"));
            continue;
        }
        Src from = r(2);
        if (e.src == 1) from = v(2);
        else if (e.src >= 5) {
            a.op(MUL, XY, 11, v(9 + e.in), c(kCTexIn, comp[e.in]));
            a.op(MOV, ZW, 11, c(kCOne, "yyyy"));
            from = r(11);
        }
        a.arl(c(kCShadow + u, "xxxx"));
        u32 at = 5;
        a.op(DPH, X, 5, from, cA(kCMtx));
        if (e.post) a.op(DPH, Y, 5, from, cA(kCMtx + 1));
        if (e.proj) a.op(DPH, Z, 5, from, cA(kCMtx + 2));
        else a.op(MOV, Z, 5, c(kCOne, "yyyy"));
        if (e.post) {
            a.op(DPH, X, 6, r(5), c(kCShadowPost + 2 * u));
            a.op(DPH, Z, 6, r(5), c(kCShadowPost + 2 * u + 1));
            at = 6;
        }
        if (e.post || e.proj) {
            a.ilu(iRCP, X, 4, r(at, "zzzz"));
            a.op(MUL, X, at, r(at), r(4, "xxxx"));
        }
        a.op(MUL, X, at, r(at), c(kCShadow + u, "yyyy"));
        a.out(MUL, Z, o, r(at, "xxxx"), r(10, "wwww"));
    }
    p.length = u16(a.finish());
}

int vpCopyProgram(u32* code) {
    Asm a{code};
    a.out(MOV, XYZW, oPos, v(0));
    a.out(MOV, XYZW, oD0, v(3));
    a.out(MOV, XYZW, oT0, v(9));
    return a.finish();
}

}  // namespace rt::nv
