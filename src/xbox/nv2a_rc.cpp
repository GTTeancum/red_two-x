// See nv2a_rc.h.
//
// A TEV stage gives (d + a (1 - c) + b c + bias) * scale, or d minus the middle terms; an NV2A
// combiner stage gives (A B + C D) scaled, color and alpha side by side. Whenever one of the
// three terms is zero (nearly always in practice) one combiner stage does a TEV stage; else a
// first one makes the blend of a and b and a second adds d.
//
// PREV lives in R0, a TEV register a stage writes in R1 or a register that is free (the unused
// color or texture registers), constants in the two factors each combiner stage has.
#include "nv2a_rc.h"

#include <cstring>

#include "../runtime/runtime.h"

namespace rt::nv {
namespace {

enum : u8 { rZERO = 0, rC0 = 1, rC1 = 2, rFOG = 3, rV0 = 4, rV1 = 5, rT0 = 8, rR0 = 12, rR1 = 13 };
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
    int n = 0;
    u8 loc[2][4] = {};       // [alpha][TEV register]: NV register holding it, 0: still its constant
    bool sgn[2][4] = {};     // the value there may be negative
    u8 home[4] = {rR0, 0, 0, 0};
    u8 freeRegs[7];
    int freeCount = 0;

    explicit Gen(RcProgram& prog) : p(prog) {}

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
        switch (a.kind) {
        case Arg::Zero: return map == mINV ? kOne | al : mID | al;
        case Arg::One: return u8((map == mINV ? mID : map == mNEG ? kMinusOne : kOne) | al);
        case Arg::Half: return u8((map == mNEG ? kMinusHalf : kHalf) | al);
        case Arg::Reg: return u8(a.reg | al | map);
        case Arg::Fac: {
            const bool alpha = a.facA != 0;
            const u8 src = alpha ? a.facA : a.facRgb, r = factor(s, src, alpha);
            if (src >= kFacSigned) map = mEXP;
            return u8(r | (alpha ? kAlpha : 0) | map);
        }
        }
        return 0;
    }
};

}  // namespace

void rcGenerate(RcProgram& p) {
    const RcKey& k = p.key;
    p.count = 0;
    p.units = 0;
    p.ras1 = p.approximate = false;
    memset(p.fac, 0, sizeof p.fac);
    Gen g{p};

    // textures: each map and coordinate pair is a unit
    u8 unitOf[16];
    for (int s = 0; s < k.stages; s++) {
        unitOf[s] = 0xFF;
        const u16 o = k.order[s];
        if (((o >> 7) & 7) == 1) p.ras1 = true;
        if (!(o & 0x40)) continue;
        const u8 map = o & 7, coord = (o >> 3) & 7;
        int u = 0;
        while (u < p.units && (p.unit[u].map != map || p.unit[u].coord != coord)) u++;
        if (u == p.units) {
            if (p.units == 4) {
                p.approximate = true;
                continue;
            }
            p.unit[p.units++] = {map, coord};
        }
        unitOf[s] = u8(u);
    }
    for (int t = p.units; t < 4; t++) g.freeRegs[g.freeCount++] = u8(rT0 + t);
    if (!p.ras1) g.freeRegs[g.freeCount++] = rV1;
    g.freeRegs[g.freeCount++] = rR1;

    int lastReg = 0;
    for (int s = 0; s < k.stages; s++) {
        const u32 cw = k.color[s], aw = k.alpha[s];
        const u8* swapTex = k.swap[(aw >> 2) & 3];
        const u8* swapRas = k.swap[aw & 3];
        const u8 ras = (k.order[s] >> 7) & 7;
        const u8 kc = k.konst[s] & 31, ka = (k.konst[s] >> 5) & 31;

        const auto fromReg = [&](int r, bool alpha, bool forAlpha) {
            Arg a;
            if (const u8 at = g.loc[alpha][r]) {
                a.kind = Arg::Reg;
                a.reg = at;
                a.alpha = alpha;
                a.sign = g.sgn[alpha][r];
            } else {
                a.kind = Arg::Fac;
                if (alpha) a.facA = u8(kFacReg + r), a.alpha = true;
                else a.facRgb = u8(kFacReg + r);
            }
            (void)forAlpha;
            return a;
        };
        const auto tex = [&](bool alpha) {
            Arg a;
            if (unitOf[s] == 0xFF) {
                a.kind = Arg::One;  // (no texture: GX gives white)
                return a;
            }
            a.kind = Arg::Reg;
            a.reg = u8(rT0 + unitOf[s]);
            a.alpha = alpha ? swapTex[3] == 3 : (swapTex[0] == 3 && swapTex[1] == 3 && swapTex[2] == 3);
            if (k.intensity >> (k.order[s] & 7) & 1) a.alpha = false;  // (all four are the same)
            return a;
        };
        const auto rasc = [&](bool alpha) {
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
        const auto colorArg = [&](u32 v) {
            Arg a;
            switch (v) {
            case 0: return fromReg(0, false, false);
            case 1: return fromReg(0, true, false);
            case 2: return fromReg(1, false, false);
            case 3: return fromReg(1, true, false);
            case 4: return fromReg(2, false, false);
            case 5: return fromReg(2, true, false);
            case 6: return fromReg(3, false, false);
            case 7: return fromReg(3, true, false);
            case 8: return tex(false);
            case 9: a = tex(true); return a;
            case 10: return rasc(false);
            case 11: return rasc(true);
            case 12: a.kind = Arg::One; return a;
            case 13: a.kind = Arg::Half; return a;
            case 14: return konst(kc, false);
            default: return a;
            }
        };
        const auto alphaArg = [&](u32 v) {
            Arg a;
            switch (v) {
            case 0: return fromReg(0, true, true);
            case 1: return fromReg(1, true, true);
            case 2: return fromReg(2, true, true);
            case 3: return fromReg(3, true, true);
            case 4: return tex(true);
            case 5: return rasc(true);
            case 6: return konst(ka, true);
            default: return a;
            }
        };

        struct Side {
            Half first, second;
            bool two = false;
            u32 op = 0;    // the output's scale and bias
            u8 dest = 0;   // TEV register
            bool sign = false;
        } side[2];
        for (int al = 0; al < 2; al++) {
            const u32 w = al ? aw : cw;
            Arg a, b, c, d;
            bool signedConst = false;
            if (al) a = alphaArg((w >> 13) & 7), b = alphaArg((w >> 10) & 7), c = alphaArg((w >> 7) & 7), d = alphaArg((w >> 4) & 7);
            else a = colorArg((w >> 12) & 15), b = colorArg((w >> 8) & 15), c = colorArg((w >> 4) & 15), d = colorArg(w & 15);
            // d alone has a sign (a, b and c are the registers' low 8 bits)
            if (d.kind == Arg::Fac) {
                const bool fromAlpha = d.facA != 0;
                u8& f = fromAlpha ? d.facA : d.facRgb;
                if (f >= kFacReg && f < kFacReg + 4 && (k.negative >> (f - kFacReg + (fromAlpha ? 4 : 0)) & 1)) {
                    f = u8(f - kFacReg + kFacSigned);
                    signedConst = true;
                }
            }
            u32 bias = (w >> 16) & 3, scale = (w >> 20) & 3;
            const bool sub = (w >> 18) & 1, clamp = (w >> 19) & 1;
            Side& o = side[al];
            o.dest = (w >> 22) & 3;
            if (bias == 3) {  // a comparison: d + (a > b ? c : 0); c taken as if it held
                p.approximate = true;
                bias = scale = 0;
                a = c;
                b = c = Arg{};
            }
            struct Term {
                Arg x, y;
                u8 mx, my;
            } t[4];
            int terms = 0;
            const u8 plus = sub ? mNEG : mID;
            if (same(a, b)) {
                if (a.kind != Arg::Zero) t[terms++] = {a, Arg{Arg::One}, plus, mID};
            } else {
                if (a.kind != Arg::Zero && c.kind != Arg::One) t[terms++] = {a, c, plus, mINV};
                if (b.kind != Arg::Zero && c.kind != Arg::Zero) t[terms++] = {b, c, plus, mID};
            }
            const int blend = terms;
            if (d.kind != Arg::Zero) t[terms++] = {d, Arg{Arg::One}, u8(d.sign ? mSIGNED : mID), mID};
            if (bias == 1) t[terms++] = {Arg{Arg::Half}, Arg{Arg::One}, mID, mID};
            static const u32 kScale[4] = {0, 2, 4, 6};
            o.op = kScale[scale];
            if (bias == 2) o.op = scale == 1 ? 3 : scale == 0 ? 1 : o.op;
            o.sign = !clamp && (sub || bias == 2 || d.sign || signedConst);
            const auto fill = [](Half& h, const Term& x, int at) {
                h.x[at] = x.x, h.x[at + 1] = x.y;
                h.map[at] = x.mx, h.map[at + 1] = x.my;
            };
            if (terms <= 2) {
                for (int i = 0; i < terms; i++) fill(o.second, t[i], 2 * i);
            } else {
                o.two = true;
                for (int i = 0; i < blend && i < 2; i++) {
                    t[i].mx = mID;
                    fill(o.first, t[i], 2 * i);
                }
                // (the blend comes back from a temporary, below; then d, or the bias)
                if (blend < terms) fill(o.second, t[blend], 2);
                if (terms - blend > 1) p.approximate = true;
                o.second.map[0] = plus;
            }
        }

        const bool two = side[0].two || side[1].two;
        if (p.count + (two ? 2 : 1) > 8) {
            p.approximate = true;
            break;
        }
        const auto emit = [&](const Half& h, bool alpha, u32 op, u8 dst) {
            u32 in = 0;
            for (int i = 0; i < 4; i++) {
                Arg x = h.x[i];
                if (alpha && x.kind != Arg::Reg && x.kind != Arg::Fac) x.alpha = true;
                in = (in << 8) | g.byteOf(p.count, x, h.map[i]);
            }
            const u32 out = (op << 15) | (u32(dst) << 8);
            if (alpha) p.alphaIn[p.count] = in, p.alphaOut[p.count] = out;
            else p.colorIn[p.count] = in, p.colorOut[p.count] = out;
        };
        if (two) {
            // a register for the blend: a free one, or the destination when nothing reads it now
            u8 temp = g.freeCount ? g.freeRegs[g.freeCount - 1] : g.homeOf(side[side[0].two ? 0 : 1].dest);
            for (int al = 0; al < 2; al++) {
                if (side[al].two) {
                    emit(side[al].first, al, 0, temp);
                    Arg back;
                    back.kind = Arg::Reg;
                    back.reg = temp;
                    back.alpha = al;
                    side[al].second.x[0] = back;
                    side[al].second.x[1] = Arg{Arg::One};
                    side[al].second.map[1] = mID;
                } else if (al) {
                    p.alphaIn[p.count] = 0x10101010, p.alphaOut[p.count] = 0;
                } else {
                    p.colorIn[p.count] = 0, p.colorOut[p.count] = 0;
                }
            }
            p.count++;
        }
        for (int al = 0; al < 2; al++) emit(side[al].second, al, side[al].op, g.homeOf(side[al].dest));
        p.count++;
        for (int al = 0; al < 2; al++) {
            g.loc[al][side[al].dest] = g.homeOf(side[al].dest);
            g.sgn[al][side[al].dest] = side[al].sign;
        }
        lastReg = side[0].dest;
    }
    if (!p.count) {
        p.count = 1;
        p.colorIn[0] = p.colorOut[0] = p.alphaOut[0] = 0;
        p.alphaIn[0] = 0x10101010;
    }
    // final combiner: A B + (1 - A) C + D, alpha from G
    const u8 out = g.home[lastReg] ? g.home[lastReg] : rR0;
    if (k.fog) p.final0 = (u32(rFOG | kAlpha) << 24) | (u32(out) << 16) | (u32(rFOG) << 8);
    else p.final0 = out;
    p.final1 = (u32(out | kAlpha) << 8) | 0x80;
}

}  // namespace rt::nv
