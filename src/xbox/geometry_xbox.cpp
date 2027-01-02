// The game's small steps of geometry (decomp/src/Engine/Math.cpp, Placement.cpp), a few thousand a frame, for the Pentium
// III's vector unit: written for the Gekko's pairs they come out long
#include <algorithm>

#include "gen.h"
#include "guest_xbox.h"
#include "simd_xbox.h"

namespace rt {
namespace {

void store(u32 to, const simd::Mtx& m) {  // (simd::done() after it)
    for (int i = 0; i < 3; i++) simd::turn16(g_base + to + 16 * i, m.m[i]);
}
// axes (three), place, and far behind them how large it is
void matrixOf(simd::Mtx& to, u32 placement) {
    simd::Mtx in;
    for (int i = 0; i < 3; i++) simd::turn16(in.m[i], at(placement) + 16 * i);
    simd::done();
    const __m128 a = _mm_load_ps(in.m[0]), b = _mm_load_ps(in.m[1]), c = _mm_load_ps(in.m[2]), by = _mm_set1_ps(getf(placement + 64));
    const __m128 t = _mm_shuffle_ps(a, b, _MM_SHUFFLE(1, 0, 3, 3));
    __m128 x = _mm_mul_ps(a, by), y = _mm_mul_ps(_mm_shuffle_ps(t, t, _MM_SHUFFLE(3, 3, 2, 0)), by), z = _mm_mul_ps(_mm_shuffle_ps(b, c, _MM_SHUFFLE(0, 0, 3, 2)), by);
    __m128 p = _mm_shuffle_ps(c, c, _MM_SHUFFLE(3, 3, 2, 1));
    _MM_TRANSPOSE4_PS(x, y, z, p);
    _mm_store_ps(to.m[0], x), _mm_store_ps(to.m[1], y), _mm_store_ps(to.m[2], z);
}
// a point through a matrix (by: 1), or a direction (0)
void through(const u32 out, const simd::Mtx& m, u32 point, float by) {
    const float x = getf(point), y = getf(point + 4), z = getf(point + 8);
    for (u32 i = 0; i < 3; i++) putf(out + 4 * i, m.m[i][0] * x + m.m[i][1] * y + m.m[i][2] * z + m.m[i][3] * by);
}
float length(u32 v) {
    const float x = getf(v), y = getf(v + 4), z = getf(v + 8);
    return simd::root(x * x + y * y + z * z);
}

}  // namespace

void hle_MatrixMultiply(Ctx& c) {  // (out, a, b)
    simd::Mtx a, b, out;
    simd::load(a, at(c.r[4])), simd::load(b, at(c.r[5]));
    simd::multiply(out, a, b);
    store(c.r[3], out);
    simd::done();
}
void hle_MatrixPoint(Ctx& c) {  // (out, m, v)
    simd::Mtx m;
    simd::load(m, at(c.r[4]));
    simd::done();
    through(c.r[3], m, c.r[5], 1.f);
}
void hle_MatrixTurn(Ctx& c) {
    simd::Mtx m;
    simd::load(m, at(c.r[4]));
    simd::done();
    through(c.r[3], m, c.r[5], 0.f);
}
void hle_PlacementMatrix(Ctx& c) {  // (place, m)
    simd::Mtx m;
    matrixOf(m, c.r[3]);
    store(c.r[4], m);
    simd::done();
    c.r[3] = c.r[4];
}
void hle_VecLength(Ctx& c) { c.f[1] = length(c.r[3]); }
void hle_VecNormalize(Ctx& c) {
    const u32 v = c.r[3];
    const float l = length(v);
    if (l > getf(c.r[2] - 23844))
        for (u32 i = 0; i < 3; i++) putf(v + 4 * i, getf(v + 4 * i) * (1.f / l));
    c.f[1] = l;
}
// The ball around a model at a place: worked out once a frame. 0: there is no such model
u32 modelSphere(u32 place, u32 handle) {
    const u32 slot = 4 * (handle & 0xFFF);
    u32 model = 0;
    if (handle && handle >> 12 == get32(get32(0x7FDECEF8) + slot)) model = get32(get32(0x7FDECEF4) + slot);
    if (!model) return 0;
    const u32 sphere = model + 0x1B8;
    if (!get8(model + 529)) {
        const u32 package = get32(model);
        const s32 bone = s32(get32(package + 100));
        put32(sphere + 12, get32(package + 96));
        u32 middle = package + 0x54;
        simd::Mtx m;
        if (bone > 0) {
            simd::load(m, at(get32(model + 472) + 48 * (bone - 1)));
            simd::done();
            through(sphere, m, middle, 1.f);
            middle = sphere;
        }
        matrixOf(m, place);
        through(sphere, m, middle, 1.f);
        g_base[model + 529] = 1;
    }
    return sphere;
}
void hle_ModelSphereAt(Ctx& c) {  // (place, handle, out)
    const u32 sphere = modelSphere(c.r[3], c.r[4]), out = c.r[5];
    if (!sphere) return ORIG(ModelSphereAt)(c);
    if (out)
        for (u32 i = 0; i < 16; i += 4) *reinterpret_cast<u32*>(g_base + out + i) = *reinterpret_cast<const u32*>(at(sphere + i));
    c.r[3] = sphere;
}

// --- rays through the tree of objects (decomp/src/Game/RayCast.cpp) -----------------------------------
// RayThroughNode (node, from, way, flags, hit, kinds, number of kinds; length, radius). What the ray misses, nearly everything,
// is thrown out here; the game's own RayThroughItems gets the rest, one object at a time.
namespace {
struct ObjectRay {
    enum { kBox = 0x20, kItems = 0x2C, kPart = 0x3C, kDistance = 0x40, kPaused = 0x7A, kPlace = 0x84, kModel = 0xC8 };
    Ctx& c;
    const u32 from, way, flags, hit, kinds, room;  // room: of the game's stack, for a node with one item
    const s32 numKinds;
    const float radius;
    float at[3], dir[3], square;  // dir: for a length of 1, or what the game gave

    bool isAny(u32 object) const {
        const s32 lists = s32(get8(object + 0x79));
        for (s32 k = 0; k < numKinds; k++) {
            const u32 kind = *reinterpret_cast<const u32*>(rt::at(kinds + 4 * k));
            for (s32 i = lists - 1; i >= 0; i--)
                if (*reinterpret_cast<const u32*>(rt::at(object + 0x48 + 4 * i)) == kind) return true;
        }
        return false;
    }
    bool misses(u32 object, float length) const {  // RaySphere, a little on the safe side
        if (flags & kBox || get32(get32(object + 0x80) + 0x24) != 0x7FC0E194) return false;  // (not the ball, or not WObjectFindSphere)
        const u32 handle = get32(object + kModel);
        if (!handle) return true;
        const u32 sphere = modelSphere(object + kPlace, handle);
        if (!sphere) return false;
        float to[3], along = 0.f, distance = 0.f;
        for (int i = 0; i < 3; i++) to[i] = getf(sphere + 4 * i) - at[i], along += to[i] * dir[i], distance += to[i] * to[i];
        const float reach = (getf(sphere + 12) + radius) * 1.001f + .001f, near = reach * reach;
        if (distance <= near) return false;
        if (along < 0.f) return true;
        // along / |dir|: how far along the line it is nearest
        if ((distance - near) * square > along * along) return true;
        const float end = length * square + reach * simd::root(square);
        return along > end;
    }
    bool items(u32 node, float length) {  // RayThroughItems
        bool any = false;
        for (u32 item = get32(node + kItems); item; item = get32(item + 8)) {
            const u32 object = get32(item + 12);
            if (const u32 next = get32(item + 8)) simd::ahead(rt::at(next));
            if (get16(object + kPaused) || !isAny(object) || misses(object, length)) continue;
            put32(room + kItems, room + 0x40);
            put32(room + 0x48, 0), put32(room + 0x4C, object);
            if (!walkItems(room, length)) continue;
            any = true;
            length *= getf(hit + kPart);
            if (length == 0.f) break;
        }
        return any;
    }
    bool walkItems(u32 node, float length) {
        putArg(c, 1, length), putArg(c, 2, radius);
        return call(c, 0x7FCAC880, node, from, way, flags, hit, kinds, numKinds) & 0xFF;
    }
    bool sideways(u32 node, float length) const {  // whether it comes over a square
        float first = 0.f, last = length;
        for (const int i : {0, 2}) {
            const float low = getf(node + 0x14 + 4 * i) - radius, high = getf(node + 0x20 + 4 * i) + radius;
            if (dir[i] == 0.f) {
                if (at[i] < low || at[i] > high) return false;
                continue;
            }
            const float by = 1.f / dir[i], a = (low - at[i]) * by, b = (high - at[i]) * by;
            first = std::max(first, std::min(a, b)), last = std::min(last, std::max(a, b));
        }
        return first <= last * 1.0001f + .001f;
    }
    bool node(u32 n, float length) {
        const float whole = length;
        bool any = false;
        if (get32(n + kItems) && items(n, length)) {
            any = true;
            length *= getf(hit + kPart);  // (as the game does it: the last one's alone)
            if (length == 0.f) return true;
        }
        for (u32 i = 0; i < 4; i++) {
            const u32 child = get32(n + 4 * i);
            if (!child || !sideways(child, length) || !node(child, length)) continue;
            length *= getf(hit + kPart);
            if (length == 0.f) return true;
            any = true;
        }
        if (any) putf(hit + kPart, getf(hit + kDistance) / whole);
        return any;
    }
};
}  // namespace

void hle_RayThroughNode(Ctx& c) {
    const Frame frame(c, 0x60);
    ObjectRay ray{c, c.r[4], c.r[5], c.r[6], c.r[7], c.r[8], frame.room(), s32(c.r[9]), float(c.f[2]), {}, {}, 0.f};
    for (int i = 0; i < 3; i++) ray.at[i] = getf(ray.from + 4 * i), ray.dir[i] = getf(ray.way + 4 * i), ray.square += ray.dir[i] * ray.dir[i];
    c.r[3] = ray.node(c.r[3], float(c.f[1]));
}

}  // namespace rt
