// The rows of the heightmap terrain's vertices (Hoth, Tatooine, Endor...), which the game makes anew
// every frame: decomp/src/Engine/HeightTerrain.cpp has them as C++, this is the same in whole numbers.
// A vertex is 11 bytes: x, height (128ths), z, shade, alpha and the normal; a corner of the map 7:
// height, normal (3) and what is not used here.
#include <string.h>

#include "gen.h"
#include "runtime.h"
#include "table.h"

namespace rt {
namespace {

constexpr s32 kMorphed = 0x08000000;  // from here on a corner is where the next level has it
constexpr u32 kCorner = 7, kVertex = 11;

struct Place {  // RowPlace
    const s8* corner;
    const u8* shade;
    s32 left, size;
    void next() { corner += kCorner, shade++, left--; }
    void nextAround() {
        next();
        if (!left) corner -= size;
    }
};

// Vertices go to the gather pipe (the game has it lead to its vertex buffer meanwhile).
struct Out {
    u8* p = g_pipe;
    void room() {
        if (p < g_pipeEnd - 64) return;
        g_pipe = p;
        pipeSync();
        p = g_pipe;
    }
    void put(u32 x, s32 height, u32 z, u32 shade, u32 alpha, s32 nx, s32 ny, s32 nz) {
        u32 w[2] = {__builtin_bswap32(x << 16 | (u32(height) & 0xFFFF)), __builtin_bswap32(z << 16 | shade << 8 | alpha)};
        memcpy(p, w, 8);
        p[8] = u8(nx), p[9] = u8(ny), p[10] = u8(nz);
        p += kVertex;
    }
};

// n / 2^k as the processor stores a float: toward zero
inline s32 down(s32 n, int k) { return (n + ((n >> 31) & ((1 << k) - 1))) >> k; }

// A corner as it is
inline void putCorner(Out& o, u32 x, u32 z, const s8* c, u32 shade, u32 alpha) { o.put(x, c[0] * 128, z, shade, alpha, c[1], c[2], c[3]); }

// The middle of two
inline void putMiddle(Out& o, u32 x, u32 z, const s8* a, u32 sa, const s8* b, u32 sb) {
    o.put(x, (a[0] + b[0]) * 64, z, (sa + sb) >> 1, 0, down(a[1] + b[1], 1), down(a[2] + b[2], 1), down(a[3] + b[3], 1));
}

// A corner of its own level, on its way to the middle of a and b (0 < morph < kMorphed)
inline void putMix(Out& o, u32 x, u32 z, const s8* c, u32 sc, const s8* a, u32 sa, const s8* b, u32 sb, s32 morph) {
    const s32 m = morph >> 11;  // of 65536
    const auto mix = [m](s32 own, s32 a, s32 b) { return own * 131072 + (a + b - 2 * own) * m; };
    o.put(x, down(mix(c[0], a[0], b[0]), 10), z, u32(mix(s32(sc), s32(sa), s32(sb))) >> 17, m ? u32(65536 - m) >> 8 : 255,
          down(mix(c[1], a[1], b[1]), 17), down(mix(c[2], a[2], b[2]), 17), down(mix(c[3], a[3], b[3]), 17));
}

inline const u8* at(u32 a) { return g_base + a; }

struct Args {
    u32 x, z, step, corners, sizes, left, shades;
    s32 count, way, morph, morphStep, morphStep2;
    explicit Args(const Ctx& c) {
        x = c.r[3], z = c.r[4], count = s32(c.r[5]), step = c.r[6], way = s32(c.r[7]);
        morph = s32(c.r[8]), morphStep = s32(c.r[9]), morphStep2 = s32(c.r[10]);
        corners = rd32(c.r[1] + 8), sizes = rd32(c.r[1] + 12), left = rd32(c.r[1] + 16), shades = rd32(c.r[1] + 20);
    }
    void go() { x += step, morph += morphStep, morphStep += morphStep2; }
    Place place(int n, int sizeOf) const {
        return {reinterpret_cast<const s8*>(at(rd32(corners + 4 * n))), at(rd32(shades + 4 * n)), s32(rd32(left + 4 * n)),
                s32(rd32(sizes + 4 * sizeOf)) * s32(kCorner)};
    }
    void keep(int n, const Place& p, bool withLeft = true) const {
        wr32(corners + 4 * n, u32(reinterpret_cast<const u8*>(p.corner) - g_base));
        wr32(shades + 4 * n, u32(p.shade - g_base));
        if (withLeft) wr32(left + 4 * n, u32(p.left));
    }
};

void rowLast(Args a) {
    Out o;
    Place own = a.place(3, 3);
    s32 n = a.count;
    do {
        o.room();
        const s8* const c = own.corner;
        s32 height = c[0] * 128;
        if (a.morph > 0) {  // down to -256, by the square of the part
            const u32 m = u32(a.morph) >> 11 & 0xFFFF, part = m * m;
            const s64 h = (s64(c[0]) << 32) + s64(-256 - c[0]) * part;
            height = s32((h + ((h >> 63) & ((1 << 25) - 1))) >> 25);
            if (height < -32768) height = -32768;
        }
        o.put(a.x, height, a.z, *own.shade, 255, c[1], c[2], c[3]);
        a.go();
        own.nextAround();
    } while (--n);
    a.keep(3, own);
    g_pipe = o.p;
    if (o.p >= g_pipeEnd) pipeSync();
}

// A corner that the next level has too: on its way to that one
inline void putOuter(Out& o, const Args& a, const Place& own, const Place& to) {
    if (a.morph >= kMorphed) putCorner(o, a.x, a.z, to.corner, *to.shade, 0);
    else if (a.morph > 0) putMix(o, a.x, a.z, own.corner, *own.shade, to.corner, *to.shade, to.corner, *to.shade, a.morph);
    else putCorner(o, a.x, a.z, own.corner, *own.shade, 255);
}

void rowOuter(Args a) {
    Out o;
    Place own = a.place(3, 3), next = a.place(1, 1), to = a.place(0, 0);
    for (s32 n = a.count >> 1; n; n--) {
        o.room();
        putOuter(o, a, own, to);
        own.next();
        a.go();
        if (a.morph >= kMorphed) {
            if (!a.way) putMiddle(o, a.x, a.z, to.corner, *to.shade, next.corner, *next.shade);
            else if (a.way > 0) putCorner(o, a.x + u32(a.way), a.z, next.corner, *next.shade, 0);
            else putCorner(o, a.x + u32(a.way), a.z, to.corner, *to.shade, 0);
        } else if (a.morph > 0) {
            putMix(o, a.x, a.z, own.corner, *own.shade, to.corner, *to.shade, next.corner, *next.shade, a.morph);
        } else {
            putCorner(o, a.x, a.z, own.corner, *own.shade, 255);
        }
        a.go();
        to.corner = next.corner, to.shade++;
        next.nextAround();
        own.nextAround();
    }
    o.room();
    putOuter(o, a, own, to);
    own.next();
    a.keep(0, to, false), a.keep(1, next), a.keep(3, own);
    g_pipe = o.p;
    if (o.p >= g_pipeEnd) pipeSync();
}

void rowInner(Args a) {
    Out o;
    Place own = a.place(3, 3), above = a.place(0, 0), below = a.place(2, 0);
    const s32 last = a.count >> 1;
    const auto put = [&] {
        if (a.morph >= kMorphed) putMiddle(o, a.x, a.z, above.corner, *above.shade, below.corner, *below.shade);
        else if (a.morph > 0) putMix(o, a.x, a.z, own.corner, *own.shade, above.corner, *above.shade, below.corner, *below.shade, a.morph);
        else putCorner(o, a.x, a.z, own.corner, *own.shade, 255);
    };
    for (s32 i = 0;; i++) {
        o.room();
        if (a.morph >= kMorphed && !i) putCorner(o, a.x, a.z - u32(a.way), above.corner, *above.shade, 0);
        else if (a.morph >= kMorphed && i == last) putCorner(o, a.x, a.z + u32(a.way), below.corner, *below.shade, 0);
        else put();
        own.next();
        if (i == last) break;
        a.go();
        above.nextAround();
        put();
        a.go();
        below.nextAround();
        own.nextAround();
    }
    a.keep(0, above), a.keep(2, below), a.keep(3, own);
    g_pipe = o.p;
    if (o.p >= g_pipeEnd) pipeSync();
}

#ifdef R2_XBOX_SERIAL
// Test builds: now and then the game's own code after it, from the same state, and whether the bytes agree
void check(Ctx& c, const char* name, void (*orig)(Ctx&), void (*row)(Args)) {
    static u32 turn = 0, wrong = 0, near = 0, checked = 0;
    static u8 made[1600];
    const Args a(c);
    const u32 bytes = u32(a.count >> 1) * 2 * kVertex + kVertex;
    if (++turn & 63 || bytes > sizeof made) return row(a);
    u32 kept[2][12];
    const auto state = [&](u32* k) {
        for (int i = 0; i < 4; i++) k[i] = rd32(a.corners + 4 * i), k[4 + i] = rd32(a.left + 4 * i), k[8 + i] = rd32(a.shades + 4 * i);
    };
    u32 before[12];
    state(before);
    pipeSync();
    u8* const from = g_pipe;
    row(a);
    const u32 n = u32(g_pipe - from);
    memcpy(made, from, n);
    g_pipe = from;
    state(kept[0]);
    for (int i = 0; i < 4; i++) wr32(a.corners + 4 * i, before[i]), wr32(a.left + 4 * i, before[4 + i]), wr32(a.shades + 4 * i, before[8 + i]);
    orig(c);
    state(kept[1]);
    if (const u32 k = n - u32(g_pipe - from); k && !(k & 31)) return;  // (an interrupt moved the bursts on)
    checked++;
    if (u32(g_pipe - from) != n || memcmp(kept[0], kept[1], sizeof kept[0])) {
        if (wrong++ < 10) logf("height", "%s: %u bytes for %u, or not the same state after it", name, n, u32(g_pipe - from));
        return;
    }
    for (u32 i = 0; i < n; i += kVertex) {
        const u8 *x = made + i, *y = from + i;
        if (!memcmp(x, y, kVertex)) continue;
        const s32 h = s16(x[2] << 8 | x[3]) - s16(y[2] << 8 | y[3]);
        bool far = memcmp(x, y, 2) || memcmp(x + 4, y + 4, 2) || h < -1 || h > 1;
        for (int k = 6; k < 11; k++) far |= u8(x[k] - y[k] + 1) > 2;
        near++;
        if (far && wrong++ < 10)
            logf("height", "%s, vertex %u of %u, morph %08X: %02X%02X %02X%02X %02X%02X %02X %02X %02X %02X %02X, not %02X%02X %02X%02X %02X%02X %02X %02X %02X %02X %02X", name, i / kVertex, n / kVertex, u32(a.morph),
                 x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], x[8], x[9], x[10], y[0], y[1], y[2], y[3], y[4], y[5], y[6], y[7], y[8], y[9], y[10]);
    }
    if (!(checked & 1023)) logf("height", "%u rows checked: %u wrong, %u vertices off by one", checked, wrong, near);
}
#define ROW(name, row) check(c, #name, +[](Ctx& c) { ORIG(name)(c); }, row)
#else
#define ROW(name, row) row(Args(c))
#endif

}  // namespace

void hle_HeightRowLast(Ctx& c) { ROW(HeightRowLast, rowLast); }
void hle_HeightRowOuter(Ctx& c) { ROW(HeightRowOuter, rowOuter); }
void hle_HeightRowInner(Ctx& c) { ROW(HeightRowInner, rowInner); }

}  // namespace rt
