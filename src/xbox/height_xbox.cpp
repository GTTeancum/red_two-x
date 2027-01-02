// The rows of the heightmap terrain's vertices (Hoth, Tatooine, Endor...), which the game makes anew
// every frame: decomp/src/Engine/HeightTerrain.cpp has them as C++, this is the same in whole numbers.
// A vertex is 11 bytes: x, height (128ths), z, shade, alpha and the normal; a corner of the map 7:
// height, normal (3) and what is not used here. The vertices go straight into a buffer the graphics chip
// reads, in its own format, and the blocks of the map out as numbers of vertices: gfx::groundDraw.
#include <string.h>

#include <algorithm>
#include <utility>

#include "ground_xbox.h"
#include "mesh_xbox.h"
#include "hw/gx_fifo.h"
#include "gen.h"
#include "runtime.h"
#include "simd_xbox.h"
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

// Where the vertices go: the chip's own buffer (ground_xbox.h; write-combined: written once, in order).
gfx::GroundVertex* s_out = nullptr;

inline void putVertex(u32 xy, u32 z, u32 shade, u32 alpha, s32 nx, s32 ny, s32 nz) {
    gfx::GroundVertex* const v = s_out++;
    v->xy = xy;
    v->z = (z & 0xFFFF) | shade << 24;
    v->normal = (u32(nx) << 3 & 0x7FF) | (u32(ny) << 3 & 0x7FF) << 11 | u32(nz) << 24;
    v->color = alpha << 24 | shade * 0x010101u;
}
struct Out {
    static void put(u32 x, s32 height, u32 z, u32 shade, u32 alpha, s32 nx, s32 ny, s32 nz) { putVertex((x & 0xFFFF) | u32(height) << 16, z, shade, alpha, nx, ny, nz); }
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
    putOuter(o, a, own, to);
    own.next();
    a.keep(0, to, false), a.keep(1, next), a.keep(3, own);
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
}

constexpr u32 kTerrains = 0x7FDF5E60u, kWalk = 0x7FDF5FD4u;  // gHeightTerrains, gHeightWalk (HeightTerrain.hpp)

// The water's rows are the same, only that its height at a corner is that of its waves there (s16, 128ths), its normal the
// way between two corners and how far the waves fall in x and z over it, and its alpha how deep the ground lies below.
struct Water {  // or two of them added up
    s32 height, shade, depth, nx, ny, nz;
    Water operator+(const Water& b) const { return {height + b.height, shade + b.shade, depth + b.depth, nx + b.nx, ny + b.ny, nz + b.nz}; }
};
struct Waves {
    const u8* waves;
    const u16 *places, *blocks;
    float perDepth;
    s32 deep, scale;
    Waves() {
        waves = at(rd32(kTerrains + 0x74) + 2 * rd32(kWalk + 0x1FC));
        places = reinterpret_cast<const u16*>(at(rd32(kTerrains + 0x78)));
        blocks = reinterpret_cast<const u16*>(at(rd32(kTerrains + 0x7C)));
        perDepth = bflt(rd32(kWalk + 0x204)) / 128.f;
        const bool some = perDepth > 1.f / 128;
        deep = some ? s32(255.f / perDepth) + 1 : 0x7FFFFFFF;
        scale = some ? s32(perDepth * 65536.f) : 0;
    }
    struct Row {  // of the corners at a z
        const u16 *places, *blocks;
    };
    Row row(u32 z) const { return {places + (z & 0xF0), blocks + (z >> 4 & 0xF0)}; }
    const u8* place(Row r, u32 x) const {
        const u32 i = u32(r.places[x >> 4 & 15] ^ r.blocks[x >> 8 & 15]);
        return waves + (i >> 8 | (i & 0xFF) << 8);
    }
    s32 slope(Row r, u32 x) const { return *reinterpret_cast<const s8*>(place(r, x) + 0x400); }
    Water corner(Row own, Row above, Row below, u32 x, u32 way, s32 nx, const s8* c, u32 shade) const {
        const s32 h = s16(gxBe16(place(own, x)));
        return {h, s32(shade), h - c[0] * 128, nx, slope(own, x - way) - slope(own, x + way), slope(above, x) - slope(below, x)};
    }
    void put(u32 x, u32 z, s32 height, s32 shade, s32 depth, s32 nx, s32 ny, s32 nz) const {
        const auto byte = [](s32 n) { return n < -128 ? -128 : n > 127 ? 127 : n; };
        putVertex((x & 0xFFFF) | u32(height) << 16, z, u32(shade), depth <= 0 ? 0 : depth >= deep ? 255 : u32(depth * scale) >> 16, byte(nx), byte(ny), byte(nz));
    }
    void put(u32 x, u32 z, const Water& w) const { put(x, z, w.height, w.shade, w.depth, w.nx, w.ny, w.nz); }
    void putHalf(u32 x, u32 z, const Water& w) const {
        put(x, z, down(w.height, 1), w.shade >> 1, down(w.depth, 1), down(w.nx, 1), down(w.ny, 1), down(w.nz, 1));
    }
    // on its way to half of what two add up to
    void putMix(u32 x, u32 z, const Water& w, const Water& two, s32 morph) const {
        const s32 m = morph >> 16;  // of 2048
        const auto mix = [m](s32 own, s32 two) { return down(own * 4096 + (two - 2 * own) * m, 12); };
        put(x, z, mix(w.height, two.height), mix(w.shade, two.shade), mix(w.depth, two.depth), mix(w.nx, two.nx), mix(w.ny, two.ny), mix(w.nz, two.nz));
    }
};

void waterLast(Args a) {
    const Waves w;
    const Waves::Row r = w.row(a.z), up = w.row(a.z - a.step), dn = w.row(a.z + a.step);
    const s32 nx = s8(-s32(a.step));
    Place own = a.place(3, 3);
    s32 n = a.count;
    do {
        Water c = w.corner(r, up, dn, a.x, a.step, nx, own.corner, *own.shade);
        if (a.morph > 0) {  // down to -256, by the square of the part
            const u32 m = u32(a.morph) >> 11 & 0xFFFF, part = m * m >> 16;
            c.height = std::max(c.height + down(-256 * 128 - c.height, 1) * s32(part >> 2) / 8192, -32768);
        }
        w.put(a.x, a.z, c);
        a.go();
        own.nextAround();
    } while (--n);
    a.keep(3, own);
}

void waterOuter(Args a) {
    const Waves w;
    const u32 step = a.step, wide = 2 * step;
    const Waves::Row r = w.row(a.z), up = w.row(a.z - step), dn = w.row(a.z + step), up2 = w.row(a.z - wide), dn2 = w.row(a.z + wide);
    const s32 nx = s8(-s32(step));
    Place own = a.place(3, 3), next = a.place(1, 1), to = a.place(0, 0);
    const auto ownCorner = [&] { return w.corner(r, up, dn, a.x, step, nx, own.corner, *own.shade); };
    const auto far = [&](const Place& p, u32 x) { return w.corner(r, up2, dn2, x, wide, 2 * nx, p.corner, *p.shade); };
    for (s32 n = a.count >> 1;; n--) {
        if (a.morph >= kMorphed) {
            w.put(a.x, a.z, far(to, a.x));
        } else if (a.morph > 0) {
            const Water t = far(to, a.x);
            w.putMix(a.x, a.z, ownCorner(), t + t, a.morph);
        } else {
            w.put(a.x, a.z, ownCorner());
        }
        own.next();
        if (!n) break;
        a.go();
        if (a.morph >= kMorphed) {
            if (!a.way) w.putHalf(a.x, a.z, far(to, a.x - step) + far(next, a.x + step));
            else if (a.way > 0) w.put(a.x + u32(a.way), a.z, far(next, a.x + step));
            else w.put(a.x + u32(a.way), a.z, far(to, a.x - step));
        } else if (a.morph > 0) {
            w.putMix(a.x, a.z, ownCorner(), far(to, a.x - step) + far(next, a.x + step), a.morph);
        } else {
            w.put(a.x, a.z, ownCorner());
        }
        a.go();
        to.corner = next.corner, to.shade++;
        next.nextAround();
        own.nextAround();
    }
    a.keep(0, to, false), a.keep(1, next), a.keep(3, own);
}

void waterInner(Args a) {
    const Waves w;
    const u32 step = a.step, wide = 2 * step;
    const Waves::Row r = w.row(a.z), up = w.row(a.z - step), dn = w.row(a.z + step), up3 = w.row(a.z - 3 * step), dn3 = w.row(a.z + 3 * step);
    const s32 nx = s8(-s32(step));
    Place own = a.place(3, 3), above = a.place(0, 0), below = a.place(2, 0);
    const s32 last = a.count >> 1;
    const auto farAbove = [&](u32 x) { return w.corner(up, up3, dn, x, wide, 2 * nx, above.corner, *above.shade); };
    const auto farBelow = [&](u32 x) { return w.corner(dn, up, dn3, x, wide, 2 * nx, below.corner, *below.shade); };
    const auto put = [&](u32 off) {
        if (a.morph >= kMorphed) {
            w.putHalf(a.x, a.z, farAbove(a.x + off) + farBelow(a.x - off));
            return;
        }
        const Water c = w.corner(r, up, dn, a.x, step, nx, own.corner, *own.shade);
        if (a.morph > 0) w.putMix(a.x, a.z, c, farAbove(a.x + off) + farBelow(a.x - off), a.morph);
        else w.put(a.x, a.z, c);
    };
    for (s32 i = 0;; i++) {
        if (a.morph >= kMorphed && !i) w.put(a.x, a.z - u32(a.way), farAbove(a.x));
        else if (a.morph >= kMorphed && i == last) w.put(a.x, a.z + u32(a.way), farBelow(a.x));
        else put(0);
        own.next();
        if (i == last) break;
        a.go();
        above.nextAround();
        put(step);
        a.go();
        below.nextAround();
        own.nextAround();
    }
    a.keep(0, above), a.keep(2, below), a.keep(3, own);
}

// What the game itself still makes of vertices (11 bytes each to the gather pipe) is taken from there
void takeVertices() {
    const u8* p = g_pipeBuf;
    for (; p + kVertex <= g_pipe; p += kVertex) {
        const auto half = [p](int at) { return u32(p[at] << 8 | p[at + 1]); };
        putVertex(half(0) | half(2) << 16, half(4), p[6], p[7], s8(p[8]), s8(p[9]), s8(p[10]));
    }
    const u32 left = u32(g_pipe - p);
    memmove(g_pipeBuf, p, left);
    g_pipe = g_pipeBuf + left;
}

constexpr u32 kRuns = 0x56;                                  // sizeof(HeightWalk::Runs)
inline u32 state(u32 at) { return rd32(kTerrains + at); }
inline s32 half(u32 a) { return s16(rd16(a)); }
void call(Ctx& c, u32 fn) { lookupFn(fn)(c); }
template <class... A> u32 call(Ctx& c, u32 fn, A... args) {
    u32 r = 3;
    ((c.r[r++] = u32(args)), ...);
    call(c, fn);
    return c.r[3];
}

// The rows of a level
template <class F> void eachRow(F f) {
    const s32 last = s32(state(0x18));
    for (s32 level = 0; level <= last; level++)
        for (u32 runs = rd32(kWalk + 0x1C0 + 4 * level); runs < rd32(kWalk + 0x1E4 + 4 * level); runs += kRuns) f(level, runs);
}

constexpr u32 kPieces = 1024;
gfx::GroundPiece s_pieces[kPieces];
u32 s_pieceCount = 0;

struct Blocks {  // what the blocks of a terrain are drawn with
    Ctx& c;
    u32 terrain, camera, frame;  // (frame: room on the game's stack)
    u32 lit = state(0x9C), litWords = state(0x98);
    s32 columns, rows;
    bool placed = false;
    Blocks(Ctx& c, u32 camera, u32 terrain) : c(c), terrain(terrain), camera(camera), columns(s32(rd16(terrain + 0x34))), rows(s32(rd16(terrain + 0x36))) {
        frame = c.r[1] - 0x80;
        wr32(frame, c.r[1]);
        c.r[1] = frame;
        wr8(kTerrains + 0x109, 0);  // mLightsOn
    }
    ~Blocks() { c.r[1] += 0x80; }
    bool isLit(s32 x, s32 z) const { return rd32(lit + 4 * ((x >> 5) + z * s32(litWords))) >> (x & 31) & 1; }
    // the matrix for the corners, for the lights, and how far the middle of a block is from its corners, squared
    void place() {
        const u32 at = frame + 0x20;
        const float cell = bflt(rd32(terrain + 0x24)), side = 64.f * cell / 16.f;
        if (!placed) {
            placed = true;
            c.f[1] = cell / 16.f, c.f[2] = bflt(rd32(terrain + 0x28)), c.f[3] = bflt(rd32(terrain + 0x2C)) / 16.f;
            call(c, 0x7FC8FE8C, at);
            call(c, 0x7FC907C8, at, terrain);
            call(c, 0x7FC90610, at, camera + 0x74, at);
        }
        c.f[1] = 2.f * side * side;
        c.ps1[1] = c.f[1];
    }
    // what the game has set goes to the chip
    void settle() {
        if (rd8(kTerrains + 0x109)) {
            call(c, 0x7FD2F168);  // no lights
            wr8(kTerrains + 0x109, 0);
        }
        if (rd32(rd32(c.r[13] - 21056) + 0x4F0)) call(c, 0x800330A4);
        gxFlushGatherPipe();
    }
    void draw(int matrix) {
        if (!s_pieceCount) return;
        settle();
        if (!gfx::groundDraw(s_pieces, s_pieceCount, matrix)) {
            static bool logged = false;
            if (!logged) logged = true, logf("height", "the ground is not drawn: it is not set up from its buffer");
        }
        s_pieceCount = 0;
    }
};

}  // namespace

// (without a buffer of ours the game draws as it did)
void hle_HeightRowLast(Ctx& c) { s_out ? rowLast(Args(c)) : ORIG(HeightRowLast)(c); }
void hle_HeightRowOuter(Ctx& c) { s_out ? rowOuter(Args(c)) : ORIG(HeightRowOuter)(c); }
void hle_HeightRowInner(Ctx& c) { s_out ? rowInner(Args(c)) : ORIG(HeightRowInner)(c); }

void hle_WaterRowLast(Ctx& c) { s_out ? waterLast(Args(c)) : ORIG(WaterRowLast)(c); }
void hle_WaterRowOuter(Ctx& c) { s_out ? waterOuter(Args(c)) : ORIG(WaterRowOuter)(c); }
void hle_WaterRowInner(Ctx& c) { s_out ? waterInner(Args(c)) : ORIG(WaterRowInner)(c); }

// How light a corner of the ground is, smoothed over the eight around it, 1 2 1 each way: HeightShades. Corners where that
// never changes have it already (as less than no times); the others have the times of day at which the sun leaves or reaches them.
void hle_HeightShades(Ctx& c) {
    struct Range {
        u32 first, last;  // blocks; big-endian
    };
    const s32 left = s32(c.r[4]), size = s32(c.r[6]), step = s32(c.r[8]), shift = s32(c.r[9]), sp = s32(c.r[1]);
    const s32 count = s32(rd32(u32(sp) + 8)), endZ = s32(rd32(u32(sp) + 16));
    const Range* const ranges = reinterpret_cast<const Range*>(at(c.r[10]));
    const s32 now = s32(rd32(kWalk + 0x1F4)), part = s32(rd32(kWalk + 0x1F8));
    const u32 table = state(0x80);
    const auto times = [&](s32 z) { return at(rd32(table + 4 * u32(z >> 7))); };
    const s32 on = size * s32(kCorner), wrap = (1 - size) * on;
    u8* out = g_base + c.r[7];
    const u8 *one = at(c.r[3]), *two, *three;
    s32 rows = s32(c.r[5]) - 1, z = s32(rd32(u32(sp) + 12));
    two = one + (rows == 0 ? wrap : on), rows--;
    three = two + (rows == 0 ? wrap : on);
    const u8 *above, *middle = times(z - step), *below = times(z);
    s32 before = 0, here = 0;
    const auto light = [now, part](const u8* p, const u8* of, u32 column) -> s32 {
        s32 l = p[4];
        const s32 n = s8(p[5]);
        if (n > 0) {
            const u8* const change = of + gxBe16(of + 2 * column) + p[6];
            for (s32 k = 0; k < n; k++) {
                if (change[k] > now) {
                    if (now + 1 == change[k]) l = l ? 255 - part : part;
                    break;
                }
                l ^= 0xFF;
            }
        }
        return l;
    };
    for (; z <= endZ; z += step) {
        above = middle, middle = below, below = times(z + step);
        intptr_t o = 0;  // from the first corner of each row
        s32 columns = left;
        const intptr_t to2 = two - one, to3 = three - one;
        for (s32 i = 0; i < count; i += 2) {
            const Range& r = ranges[i / 2];
            const s32 first = s32(__builtin_bswap32(r.first)), last = s32(__builtin_bswap32(r.last));
            const s32 endX = ((last + 1) << 7) + step;
            for (s32 x = first * 128 - step; x <= endX; x += step) {
                const u8* const p = one + o;
                simd::near(p + 4 * s32(kCorner) + 5);
                s32 sum = -s32(s16(gxBe16(p + 5)));
                if (sum <= 0) {
                    const u32 column = u32(x >> 7);
                    sum = light(p, above, column) + 2 * light(p + to2, middle, column) + light(p + to3, below, column);
                }
                *out++ = u8((before + 2 * here + sum) >> 4);
                before = here, here = sum;
                o += --columns == 0 ? (1 - size) * s32(kCorner) : s32(kCorner);
            }
            if (i < count - 2) {
                if (columns <= 0) columns += size;
                s32 skip = ((s32(__builtin_bswap32(ranges[i / 2 + 1].first)) - last - 1) * 128 >> shift) - 3;
                columns -= skip;
                if (columns <= 0) skip -= size;
                o += skip * s32(kCorner);
            }
        }
        rows--;
        one = two, two = three, three += rows == 0 ? wrap : on;
    }
}

// HeightGroundDraw (camera): how far each level of detail but the last goes, by gfx::detail(), as HeightTerrainLevels
// works it out. (The squares of corners kept around the camera are made for the full way.)
void hle_HeightGroundDraw(Ctx& c) {
    if (const s32 count = s32(state(0)); count > 0) {
        static float s_of = 1.f, s_end = 0.f;
        const float k = gfx::detail();
        const u32 ends = kTerrains + 0x38, starts = kTerrains + 0x4C, scales = kTerrains + 0x5C, reach = kTerrains + 0x28, terrain = state(4);
        const auto f = [](u32 at) { return bflt(rd32(at)); };
        if (const float end = f(ends + 4); k != s_of ? true : k != 1.f && end != s_end) {
            s_of = k;
            const float cell = 16.f / f(terrain + 0x24), half = float(rd16(terrain + 0x44)) * f(terrain + 0x24) * .70710678f;
            const s32 last = s32(state(0x18));
            for (s32 i = 0; i < last; i++) {
                const float from = i ? f(reach + 4 * i - 4) * k + half : 0.f, start = i ? cell * (half + from) : 0.f, to = cell * f(reach + 4 * i) * k;
                if (i) wr32(ends + 4 * i, fbits(from * from * cell * cell));
                wr32(starts + 4 * i, fbits(start * start)), wr32(scales + 4 * i, fbits(1.f / (to * to - start * start)));
            }
            const float from = cell * (f(reach + 4 * last - 4) * k + half);
            wr32(ends + 4 * last, fbits(from * from));
            s_end = f(ends + 4);
        }
    }
    ORIG(HeightGroundDraw)(c);
}

void hle_HeightTerrainSetup(Ctx& c) {
    gfx::groundRoom(0, 0);
    ORIG(HeightTerrainSetup)(c);
    gfx::groundRoom(state(0x14), state(0x0C));
}

// Fills this frame's vertex buffer: HeightTerrainVertices (terrain)
void hle_HeightTerrainVertices(Ctx& c) {
    gfx::GroundVertex* const buffer = gfx::groundStart(state(0x10));
    if (!buffer) return ORIG(HeightTerrainVertices)(c);
    const u32 terrain = c.r[3], cells = rd16(terrain + 0x44), step = state(0x20);
    u32 gqr[8];
    memcpy(gqr, c.gqr, sizeof gqr);
    static const u32 kGqr[8] = {0, 0x08070804, 0x07070807, 0x01040104, 0x01060106, 0x00040004, 0x10050707, 0x00060006};
    for (int i = 1; i < 8; i++) c.gqr[i] = kGqr[i];
    gxFlushGatherPipe();
    g_pipeTaker = takeVertices;
    s32 count = 0;
    eachRow([&](s32 level, u32 runs) {
        for (const auto [has, fn] : {std::pair<u32, u32>{2, 0x7FCBFDB4}, {6, 0x7FCC001C}}) {  // HeightRowGround, HeightRowWater
            if (half(runs + has) <= 0) continue;
            s_out = buffer + count;
            const s32 size = s32(call(c, fn, runs, count, level, step << level, cells >> level));
            takeVertices();
            if (size >= 0) count += size;
            else wr32(kWalk + 0x1E4 + 4 * level, runs);  // no room for it nor for what follows
        }
    });
    g_pipeTaker = nullptr;
    s_out = nullptr;
    memcpy(c.gqr, gqr, sizeof gqr);
}

// Sorts the blocks in sight by their looks and draws them: HeightTerrainTiles (camera, terrain)
bool groundTiles(Ctx& c, u32 room) {
    if (!gfx::groundReady()) return false;
    const u32 camera = c.r[3], terrain = c.r[4], cells = rd16(terrain + 0x44), looks = state(0xAC), buckets = state(0xBC), items = state(0xC0);
    // (the game's list, but in this machine's byte order; number 1 is one of the game's own, for what it is asked to do)
    struct Item {
        u16 next, vertex, stride;
        s16 column, row;
        u8 level, unused;
    };
    static_assert(sizeof(Item) == 12);
    Item* const list = reinterpret_cast<Item*>(g_base + items);
    struct {
        u16 first, last;
    } sorted[384] = {};
    Blocks blocks(c, camera, terrain);
    u32 count = 2;
    eachRow([&](s32 level, u32 runs) {
        const s32 row = half(runs + 0x48), start = half(runs), end = half(runs + 2), squares = s32(cells >> level);
        const u32 look = looks + u32(row * blocks.columns), stride = rd16(runs + 0x4E);
        auto* const of = &sorted[std::min(level, 2) * 128];
        const auto add = [&](s32 x, s32 vertex) {
            if (count >= room) return;
            auto& b = of[*reinterpret_cast<const u8*>(g_base + look + x) & 127];
            if (b.first) list[b.last].next = u16(count);
            else b.first = u16(count);
            b.last = u16(count);
            list[count++] = {0, u16(vertex), u16(stride), s16(x), s16(row), u8(level), 0};
        };
        s32 vertex = half(runs + 0x4A), i = 0;
        for (; i < start; i++, vertex++)
            for (s32 x = half(runs + 8 + 4 * i); x < half(runs + 10 + 4 * i); x++, vertex += squares) add(x, vertex);
        vertex = half(runs + 0x4C);
        for (; i < end; i++, vertex--)
            for (s32 x = half(runs + 8 + 4 * i); x > half(runs + 10 + 4 * i); x--, vertex -= squares) add(x, vertex);
    });
    const int matrix = 2 * rd16(terrain + 0x47C) + 9;  // HeightMatrixId
    const u32 pictures = state(0xA8), textures = state(0xE4), one = items + 12;
    const auto give = [&](const Item& t) {  // as the game keeps it
        wr8(one, t.level), wr16(one + 2, 0), wr16(one + 4, u16(t.column)), wr16(one + 6, u16(t.row)), wr16(one + 8, t.vertex), wr16(one + 10, t.stride);
    };
    const auto anew = [&] { wr32(kWalk + 0x200, 0x80008000u); };  // mLastPicture, mLastRow: what the chip has is not known
    anew();
    for (u32 b = 0; b < 384; b++) {
        if (!sorted[b].first) continue;
        const u32 look = rd16(buckets + 6 * b + 4), level = b >> 7;
        give(list[sorted[b].first]);
        call(c, 0x7FCC54E0, terrain, one, look, level == 0, level >= 1, level == 1);  // HeightSetLook
        const bool own = (look & 3) >= 2;
        bool lights = false;
        for (u32 n = sorted[b].first; n; n = list[n].next) {
            const Item& t = list[n];
            if (blocks.isLit(t.column, t.row)) {
                lights = true;
                continue;
            }
            u32 image = 0;
            if (own) image = rd32(textures + 32 * rd16(pictures + 4 * u32(t.column + t.row * blocks.columns)) + 12) & 0xFFFFFF;
            s_pieces[s_pieceCount++] = {image, 0, 0, t.vertex, t.stride, t.column, t.row, u16(cells >> t.level)};
            if (s_pieceCount == kPieces) blocks.draw(own ? matrix : -1);
        }
        blocks.draw(own ? matrix : -1);
        if (own) anew();
        if (!lights) continue;
        for (u32 n = sorted[b].first; n; n = list[n].next) {
            const Item t = list[n];
            if (!blocks.isLit(t.column, t.row)) continue;
            give(t);
            blocks.place();
            call(c, 0x7FCC068C, one, look, terrain, blocks.frame + 0x20);  // HeightDrawItem
        }
    }
    return true;
}

// Draws the blocks of water in sight: HeightTerrainWater (camera, terrain)
void hle_HeightTerrainWater(Ctx& c) {
    if (!gfx::groundReady()) return ORIG(HeightTerrainWater)(c);
    const u32 camera = c.r[3], terrain = c.r[4], cells = rd16(terrain + 0x44);
    Blocks blocks(c, camera, terrain);
    for (int lights = 0; lights < 2; lights++) {
        bool some = false;
        eachRow([&](s32 level, u32 runs) {
            const s32 row = half(runs + 0x48), start = half(runs + 4), end = half(runs + 6), squares = s32(cells >> level);
            const u32 stride = rd16(runs + 0x54);
            const auto add = [&](s32 x, s32 vertex) {
                const bool lit = x >= 0 && row >= 0 && x < blocks.columns && row < blocks.rows && blocks.isLit(x, row);
                some |= lit;
                if (lit != bool(lights)) return;
                if (lit) {
                    blocks.place();
                    call(c, 0x7FCC0440, terrain, level, u16(vertex), stride, x, row, blocks.frame + 0x20);  // HeightDrawWaterBlock
                    return;
                }
                s_pieces[s_pieceCount++] = {0, 0, 0, u16(vertex), u16(stride), s16(x), s16(row), u16(squares)};
                if (s_pieceCount == kPieces) blocks.draw(-1);
            };
            s32 vertex = half(runs + 0x50), i = 0;
            for (; i < start; i++, vertex++)
                for (s32 x = half(runs + 0x28 + 4 * i); x < half(runs + 0x2A + 4 * i); x++, vertex += squares) add(x, vertex);
            vertex = half(runs + 0x52);
            for (; i < end; i++, vertex--)
                for (s32 x = half(runs + 0x28 + 4 * i); x > half(runs + 0x2A + 4 * i); x--, vertex -= squares) add(x, vertex);
        });
        if (!lights) blocks.draw(-1);
        if (!some) break;
    }
}

}  // namespace rt
