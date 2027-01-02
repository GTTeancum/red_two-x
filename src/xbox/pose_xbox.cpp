// The poses of animated models (decomp/src/Engine/ModelAnim.cpp). A skeleton's file brings PowerPC code that works out
// one pose: it has the value of each curve looked up and copies the values to where the bones have them, one after
// the other. Interpreting that took far longer than what it does: the first time one is used it is read once, and
// then there is a list of what to do. Code that does anything else is still interpreted.
#include <algorithm>
#include <cstring>
#include <vector>

#include "guest_xbox.h"
#include "simd_xbox.h"

namespace rt {
namespace {
enum Base : u8 { kTracks, kJoints, kCameras, kLights, kCursors, kValues, kCurves, kFollow, kConstants, kBases,  // (as in PoseArguments)
                 kArguments, kStack, kWord, kOther };
struct Step {
    enum Kind : u8 { kFollowCurve, kCopy, kLoad, kStore, kMultiply, kAdd, kSubtract, kMultiplyAdd, kMultiplySubtract, kNegativeMultiplySubtract, kMove };
    Kind kind;
    u8 to, a, b;  // registers or bases; kFollowCurve: a: the time
    u16 at, from;  // offsets; kFollowCurve: of the curve, of its cursor; arithmetic: the third register
};
struct Pose {
    u32 code = 0, size = 0, gens = 0, sum = 0, look = 0;
    bool known = false;
    std::vector<Step> steps;
};
constexpr u32 kPoses = 64;
Pose s_poses[kPoses];
constexpr u8 kTimes = 32, kWords = 35, kRegisters = 67;  // registers: the code's, then the three times it gets, then words

u32 sumOf(u32 code, u32 size) {
    u32 h = size;
    for (u32 i = 0; i < size; i += 4) h = (__builtin_rotateleft32(h, 5) ^ rd32(code + i)) * 0x9E3779B1u;
    return h;
}
u32 gensOf(u32 code, u32 size) {
    u32 g = 0;
    for (u32 p = (code & 0x1FFFFFF) >> 12; p <= ((code + size - 1) & 0x1FFFFFF) >> 12; p++) g += g_memGen[p];
    return g;
}

// Reads the code once; false: it has something else in it
bool readCode(Pose& p) {
    struct Reg {
        Base base = kOther;
        u32 off = 0;
    } r[32], link;
    u8 f[32];  // which register's value each has
    for (u8 i = 0; i < 32; i++) f[i] = i;
    for (u8 i = 0; i < 3; i++) f[1 + i] = u8(kTimes + i);
    r[1] = {kStack, 0}, r[2] = {kConstants, 0}, r[3] = {kArguments, 0};
    std::vector<Step>& out = p.steps;
    out.clear();
    for (u32 at = 0; at < p.size; at += 4) {
        const u32 w = rd32(p.code + at), op = w >> 26, D = w >> 21 & 31, A = w >> 16 & 31, B = w >> 11 & 31, C = w >> 6 & 31;
        const s32 imm = s16(w);
        const auto fail = [&] {
            logf("pose", "code at %08X: %08X at %X is interpreted", p.code, w, at);
            return false;
        };
        // a loaded value must still be in the register it came to when another is written there
        const auto writes = [&](u32 d) {
            bool kept = false;
            for (u32 i = 0; i < 32; i++) kept |= i != d && f[i] == d;
            f[d] = u8(d);
            return !kept;
        };
        switch (op) {
        case 14:  // addi
            if (!A) return fail();
            r[D] = {r[A].base, r[A].off + u32(imm)};
            break;
        case 32:  // lwz
            if (r[A].base == kArguments && r[A].off + u32(imm) < 0x20 && !(imm & 3)) r[D] = {Base((r[A].off + u32(imm)) / 4), 0};
            else if (r[A].base == kCurves) r[D] = {kBases, r[A].off + u32(imm)};  // (kBases: a curve)
            else if (r[A].base == kStack) r[D] = {};
            else if ((r[A].base <= kValues || r[A].base == kConstants) && r[A].off + u32(imm) <= 0xFFFF) {
                out.push_back({Step::kLoad, u8(kWords + D), r[A].base, 0, 0, u16(r[A].off + u32(imm))});
                r[D] = {kWord, D};
            } else return fail();
            break;
        case 36: case 37: case 47: case 54:
            if (op == 36 && r[D].base == kWord && r[D].off == D && r[A].base <= kValues && r[A].off + u32(imm) <= 0xFFFF) {
                out.push_back({Step::kStore, r[A].base, u8(kWords + D), 0, u16(r[A].off + u32(imm)), 0});
                break;
            }
            // stw, stwu, stmw, stfd: what it has to keep
            if (r[A].base != kStack || (op == 54 && D < 14)) return fail();
            if (op == 37) r[A].off += u32(imm);
            break;
        case 46:  // lmw
            if (r[A].base != kStack) return fail();
            for (u32 i = D; i < 32; i++) r[i] = {};
            break;
        case 50:  // lfd
            if (r[A].base == kStack) {
                if (!writes(D)) return fail();
                break;
            }
            return fail();
        case 48: {  // lfs
            const u32 off = r[A].off + u32(imm);
            if (r[A].base >= kBases || r[A].base == kCurves || r[A].base == kFollow || off > 0xFFFF || !writes(D)) return fail();
            out.push_back({Step::kLoad, u8(D), r[A].base, 0, 0, u16(off)});
            break;
        }
        case 52: {  // stfs
            const u32 off = r[A].off + u32(imm);
            if (r[A].base > kValues || off > 0xFFFF) return fail();
            out.push_back({Step::kStore, r[A].base, f[D], 0, u16(off), 0});
            break;
        }
        case 59: {
            Step::Kind k;
            switch (w >> 1 & 31) {
            case 20: k = Step::kSubtract; break;
            case 21: k = Step::kAdd; break;
            case 25: k = Step::kMultiply; break;
            case 28: k = Step::kMultiplySubtract; break;
            case 29: k = Step::kMultiplyAdd; break;
            case 30: k = Step::kNegativeMultiplySubtract; break;
            default: return fail();
            }
            const bool product = k == Step::kMultiply;
            const u8 a = f[A], b = product ? f[C] : f[B], third = f[C];
            if (w & 1 || !writes(D)) return fail();
            out.push_back({k, u8(D), a, b, third, 0});
            break;
        }
        case 63:
            if ((w & 0x7FF) == 72 * 2) {  // fmr
                const u8 from = f[B];
                if (!writes(D)) return fail();
                if (from >= kTimes) f[D] = from;
                else out.push_back({Step::kMove, u8(D), from, 0, 0, 0});
                break;
            }
            return fail();
        case 31:
            if ((w & 0x7FF) == 444 * 2 && D == B) r[A] = r[D];                           // mr
            else if ((w & 0xFFFFF) == (8 << 16 | 339 << 1)) r[D] = {};                   // mflr
            else if ((w & 0xFFFFF) == (8 << 16 | 467 << 1)) link = r[D];                 // mtlr
            else return fail();
            break;
        case 19:
            if (w == 0x4E800020) return true;  // blr
            if (w != 0x4E800021 || link.base != kFollow || r[3].base != kBases || r[3].off > 0xFFFF || r[4].base != kCursors || r[4].off > 0xFFFF) return fail();
            out.push_back({Step::kFollowCurve, 0, f[1], 0, u16(r[3].off), u16(r[4].off)});
            for (u8 i = 0; i < 14; i++) f[i] = i;
            r[0] = {};
            for (int i = 3; i < 13; i++) r[i] = {};
            break;
        default: return fail();
        }
    }
    return false;
}
// A load and the store after it: one copy, where nothing else reads the register
void joinCopies(std::vector<Step>& steps) {
    u32 n = 0;
    for (u32 i = 0; i < steps.size(); i++) {
        Step s = steps[i];
        if (s.kind == Step::kLoad && i + 1 < steps.size() && steps[i + 1].kind == Step::kStore && steps[i + 1].a == s.to) {
            bool read = false;
            for (u32 k = i + 2; k < steps.size() && !read; k++) {
                const Step& t = steps[k];
                if (t.kind == Step::kFollowCurve && t.a == s.to) read = true;
                else if (t.kind == Step::kStore && t.a == s.to) read = true;
                else if (t.kind >= Step::kMultiply && (t.a == s.to || (t.kind != Step::kMove && t.b == s.to) || (t.kind >= Step::kMultiplyAdd && t.kind < Step::kMove && t.at == s.to))) read = true;
                if (t.kind != Step::kFollowCurve && t.kind != Step::kStore && t.to == s.to) break;
            }
            if (!read) s = {Step::kCopy, steps[i + 1].to, s.a, 0, steps[i + 1].at, s.from}, i++;
        }
        steps[n++] = s;
    }
    steps.resize(n);
    steps.shrink_to_fit();
}

Pose& poseFor(u32 code, u32 size) {
    static u32 s_next = 0;
    u32 i = (code >> 5) * 0x9E3779B1u >> 26;
    for (u32 tries = 0; tries < 8 && s_poses[i].code && s_poses[i].code != code; tries++) i = (i + 1) % kPoses;
    Pose& p = s_poses[i];
    if (p.code == code && p.size == size) {
        // (the code of another model may have come to the same place)
        const u32 gens = gensOf(code, size);
        if (gens == p.gens && ++p.look & 255) return p;
        p.gens = gens;
        if (p.sum == sumOf(code, size)) return p;
    }
    p.code = code, p.size = size, p.sum = sumOf(code, size), p.gens = gensOf(code, size);
    p.known = readCode(p);
    if (p.known) joinCopies(p.steps);
    else p.steps = {};
    return p;
}

// KeyTrackFollow: a curve's value at a time. The curve is a row of cubics, and the cursor stays on one of them.
void follow(Ctx& c, u32 track, u32 cursor, float time) {
    enum { kFloats = 1, kConstant = 2, kSlopes = 4, kCubics = 8 };
    const u32 kind = get8(track);
    if (kind & kConstant) return put32(cursor, get32(track + 4));
    if (kind & (kFloats | kCubics)) {
        putArg(c, 1, time);
        call(c, 0x80009FF8, track, cursor);
        return;
    }
    const u32 size = kind & kSlopes ? 12 : 10, keys = track + 12;
    const auto timeOf = [](u32 key) { return .0078125f * float(s32(get16(key))); };
    const float first = .0078125f * float(gets16(keys)), end = getf(track + 8), last = getf(cursor + 12);
    if (time < first) time = first;
    else if (time > end) time = end;
    u32 key = get32(cursor + 4);
    if (time < last) {
        while (time < timeOf(key)) key -= size;
        putf(cursor + 12, time), put32(cursor + 4, key);
    } else if (time > last) {
        const u32 stop = get32(cursor + 8) - size;
        while (key < stop && time >= timeOf(key + size)) key += size;
        putf(cursor + 12, time), put32(cursor + 4, key);
    }
    const float start = timeOf(key), x = time - start, scale = getf(track + 4);
    const auto slope = [&](u32 at) { return 6.1035156e-5f * float(gets16(at)) * scale; };
    const float a = bflt(get32(key + 4) & 0xFFFFFF00), b = bflt(get32(key + 7) & 0xFFFFFF00), d = slope(key + 2);
    float k;
    if (kind & kSlopes) {
        k = slope(key + 10);
    } else {  // the slope that ends at the next key's value
        const float length = timeOf(key + size) - start;
        k = (slope(key + 2 + size) - d) / length - length * (length * a + b);
    }
    putf(cursor, d + x * (k + x * (b + x * a)));
}
}  // namespace

// PoseCodeRun (code, size, PoseArguments; seconds, frames, frames a second)
void hle_PoseCodeRun(Ctx& c) {
    const u32 code = c.r[3], size = c.r[4], arguments = c.r[5];
    Pose* const p = (code >> 25) == 0x40 && size && size < 0x8000 ? &poseFor(code, size) : nullptr;
    if (!p || !p->known || get32(arguments + 4 * kFollow) != 0x8000A3A4) return ORIG(PoseCodeRun)(c);
    u32 base[kBases];
    for (u32 i = 0; i < 8; i++) base[i] = get32(arguments + 4 * i);
    base[kConstants] = code + size;
    float f[kRegisters];
    for (int i = 0; i < 3; i++) f[kTimes + i] = float(c.f[1 + i]);
    const Step *s = p->steps.data(), *const end = s + p->steps.size();
    for (; s < end; s++) switch (s->kind) {
        case Step::kFollowCurve:
            if (s + 2 < end && s[2].kind == Step::kFollowCurve) simd::ahead(at(get32(base[kCurves] + s[2].at)));
            follow(c, get32(base[kCurves] + s->at), base[kCursors] + s->from, f[s->a]);
            break;
        case Step::kCopy: wr32(base[s->to] + s->at, rd32(base[s->a] + s->from)); break;
        case Step::kLoad: f[s->to] = getf(base[s->a] + s->from); break;
        case Step::kStore: putf(base[s->to] + s->at, f[s->a]); break;
        case Step::kMultiply: f[s->to] = f[s->a] * f[s->b]; break;
        case Step::kAdd: f[s->to] = f[s->a] + f[s->b]; break;
        case Step::kSubtract: f[s->to] = f[s->a] - f[s->b]; break;
        case Step::kMultiplyAdd: f[s->to] = f[s->a] * f[s->at] + f[s->b]; break;
        case Step::kMultiplySubtract: f[s->to] = f[s->a] * f[s->at] - f[s->b]; break;
        case Step::kNegativeMultiplySubtract: f[s->to] = f[s->b] - f[s->a] * f[s->at]; break;
        case Step::kMove: f[s->to] = f[s->a]; break;
        }
}
}  // namespace rt
