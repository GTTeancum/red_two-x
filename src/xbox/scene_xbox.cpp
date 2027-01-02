// What the game asks of its world many times a frame, written anew for the Pentium III: rays through the trees
// of a level and through the squares that hold its objects, which trees the camera sees, which lights
// reach a model. Here is only what throws out nearly all of it; what remains goes to the game's own functions.
#include <algorithm>
#include <cmath>

#include "gen.h"
#include "guest_xbox.h"
#include "mesh_xbox.h"
#include "simd_xbox.h"

namespace rt {
namespace {

// --- the trees (decomp/src/Game/Decorations.cpp) ------------------------------------------------------
struct TreeRay {
    Ctx& c;
    u32 tree, from, way, length, what, hit, found;  // as the game gave them
    float radius;
    float at[3], line[3], full;  // where it begins, and all of its way for a length of full

    void measure() {  // (the length gets shorter with each hit)
        full = getf(length);
        for (int i = 0; i < 3; i++) line[i] = getf(way + 4 * i) * full;
    }
    // the part of it between two sides: RayBox without what was hit. Nearly always false
    static bool clip(float at, float line, float half, float& first, float& last) {
        if (line == 0.f) return std::fabs(at) <= half;
        const float by = 1.f / line, a = (half - at) * by, b = (-half - at) * by;
        first = std::max(first, std::min(a, b)), last = std::min(last, std::max(a, b));
        return first <= last;
    }
    // each half edge with the radius on it: SphereRayBox takes no more than that
    bool near(float x, float y, float z, float half) const {
        float first = 0.f, last = 1.f;
        return clip(at[0] - x, line[0], half, first, last) && clip(at[2] - z, line[2], half, first, last) && clip(at[1] - y, line[1], half, first, last);
    }
    void node(u32 n, float x, float z, float size) {
        if (!n) return;
        if (get8(n)) {
            const float half = .5f * size;
            for (u32 i = 0; i < 4; i++) {
                const float cx = i < 2 ? x + half : x - half, cz = i & 1 ? z - half : z + half, reach = half + radius;
                float first = 0.f, last = 1.f;
                if (clip(at[0] - cx, line[0], reach, first, last) && clip(at[2] - cz, line[2], reach, first, last)) node(get32(n + 4 + 4 * i), cx, cz, half);
            }
            return;
        }
        const u32 count = get8(n + 1), numbers = get32(n + 4), items = get32(tree + 0x18), models = get32(tree + 0x1C);
        for (u32 i = 0; i < count; i++) {
            const u32 number = get16(numbers + 2 * i), item = items + 0x1C * number;
            const float around = getf(models + 0x18 * get8(item + 0x16) + 0x10);
            if (near(getf(item), getf(item + 4), getf(item + 8), around + radius)) test(number);
        }
    }
    void test(u32 number) {  // by the game itself: as a leaf with nothing else in it
        const Frame frame(c, 0x20);
        const u32 leaf = frame.room();
        put32(leaf, 0x00010000), put32(leaf + 4, leaf + 8), put32(leaf + 8, number << 16);
        put32(c.r[1] + 8, leaf);  // (the middle, which a leaf does not ask for)
        c.r[3] = tree, c.r[4] = from, c.r[5] = way, c.r[6] = length, c.r[7] = what, c.r[8] = hit, c.r[9] = found, c.r[10] = leaf;
        putArg(c, 1, radius), putArg(c, 2, 1.);
        ORIG(DecorationTreeHit)(c);
        measure();
    }
};

}  // namespace

// DecorationTreeHit (tree, from, way, length, what, hit, found, node, center; radius, size)
void hle_DecorationTreeHit(Ctx& c) {
    const u32 center = get32(c.r[1] + 8);
    TreeRay ray{c, c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.r[8], c.r[9], float(c.f[1])};
    for (int i = 0; i < 3; i++) ray.at[i] = getf(ray.from + 4 * i);
    ray.measure();
    ray.node(c.r[10], getf(center), getf(center + 8), float(c.f[2]));
}

// DecorationTreeDraw (tree, camera): hundreds in sight, of a few models. The solid ones of a model go together, the
// see-through ones by how far away they are; what a lamp or a shot lights goes the long way.
namespace {
constexpr u32 kTrees = 512;
StaticPlace s_trees[kTrees];
u32 s_treeKeys[kTrees];  // see-through, nearness of the level, model, its level, tinted; the tree
u32 s_treeCount = 0;

struct Lamp {
    float x, y, z, reach;
};
u32 lampsIn(Lamp* lamps, u32 most) {  // those of LightsChoose that have a place
    const s32 count = s32(get32(0x800961D0));
    const u32 sets = get32(0x8009619C);
    u32 n = 0;
    for (s32 i = 0; i < count; i++) {
        const u32 light = 0x7FE06004 + 0x50 * get8(0x7FE0B004 + i), kind = get32(light);
        if (!(get32(light + 8) & sets) || (kind != 2 && kind != 3) || n >= most) continue;
        lamps[n++] = {getf(light + 0x1C), getf(light + 0x20), getf(light + 0x24), 3.5f * getf(light + 0x40)};
    }
    return n;
}

void treesDraw(Ctx& c, u32 models) {
    std::sort(s_treeKeys, s_treeKeys + s_treeCount);
    Lamp lamps[64];
    const u32 numLamps = lampsIn(lamps, 64);
    const StaticPlace* now[kTrees];
    for (u32 i = 0; i < s_treeCount;) {
        const u32 kind = s_treeKeys[i] >> 9, model = get32(models + 0x18 * (kind >> 3 & 255) + 4 * (kind >> 1 & 3));
        u32 n = 0;
        const u32 sphere = get32(model + 8) ? get32(get32(get32(model + 8)) + 0x10) : 0;
        const float sx = sphere ? getf(sphere) : 0.f, sy = sphere ? getf(sphere + 4) : 0.f, sz = sphere ? getf(sphere + 8) : 0.f, sr = sphere ? getf(sphere + 12) : 0.f;
        for (; i < s_treeCount && s_treeKeys[i] >> 9 == kind; i++) {
            const StaticPlace& p = s_trees[s_treeKeys[i] & 511];
            const auto& m = p.place.m;
            bool lit = false;
            if (numLamps) {
                float at[3];
                for (int k = 0; k < 3; k++) at[k] = m[k][0] * sx + m[k][1] * sy + m[k][2] * sz + m[k][3];
                for (u32 k = 0; k < numLamps && !lit; k++) {
                    const float dx = at[0] - lamps[k].x, dy = at[1] - lamps[k].y, dz = at[2] - lamps[k].z, reach = sr + lamps[k].reach;
                    lit = dx * dx + dy * dy + dz * dz < reach * reach;
                }
            }
            if (!lit) {
                now[n++] = &p;
                continue;
            }
            const Frame frame(c, 0x40);
            const u32 view = frame.room();
            for (int k = 0; k < 12; k++) putf(view + 4 * k, m[k / 4][k % 4]);
            put32(model + 0x0C, p.color);
            for (u32 pass = 0; pass < 2; pass++) call(c, 0x7FC12164, model, view, pass, 0x20080);
        }
        staticModelsDraw(c, model, now, n);
    }
    s_treeCount = 0;
}
}  // namespace

void hle_DecorationTreeDraw(Ctx& c) {
    const u32 tree = c.r[3], camera = c.r[4];
    if (get16(tree + 0x26)) call(c, 0x7FCA46CC, tree, camera + 0x24);  // DecorationTreeFollow
    const float tanX = getf(0x7FDF8088 + 8), tanY = getf(0x7FDF8088 + 12);
    const float solid = get32(0x7FDE822C) == 6 ? 230.f : 200.f;  // (Kothlis)
    float w[3][4];
    for (int i = 0; i < 12; i++) w[i / 4][i % 4] = getf(camera + 0x74 + 4 * i);
    const s32 count = gets16(tree + 0x20), fixed = gets16(tree + 0x22);
    const u32 items = get32(tree + 0x18), models = get32(tree + 0x1C);
    float radii[256];
    const u32 numModels = std::min(get8(tree + 0x30), 255u);
    for (u32 i = 0; i < numModels; i++) radii[i] = getf(models + 0x18 * i + 0x10);
    for (s32 i = 0; i < count; i++) {
        const u32 item = items + 0x1C * i;
        simd::near(at(item + 128));
        if (!get8(item + 0x17)) continue;
        const float x = getf(item), y = getf(item + 4), z = getf(item + 8);
        const float depth = w[2][0] * x + w[2][1] * y + w[2][2] * z + w[2][3];
        const bool around = get8(item + 0x18) & 1;  // one of those around the camera
        const u32 model = get8(item + 0x16);
        const float last = around ? -1000.f : -4000.f, scale = 0.0078125f * float(get8(item + 0x15)), radius = scale * radii[model];
        if (depth >= radius || depth <= last) continue;
        const float px = w[0][0] * x + w[0][1] * y + w[0][2] * z + w[0][3], far = std::fabs(depth);
        if (std::fabs(px) - radius > tanX * far) continue;
        const float py = w[1][0] * x + w[1][1] * y + w[1][2] * z + w[1][3];
        if (std::fabs(py) - radius > tanY * far) continue;
        u32 alpha = 255;
        float high = scale;
        if (around) {  // they grow as they come closer
            const float near = (depth - last) / -last;
            alpha = u32(solid * near) & 255;
            high *= std::min(2.5f * near, 1.f);
        } else if (depth <= 600.f + last) {
            alpha = u32(255.f * (depth - last) / 600.f) & 255;
        }
        const float wide = 0.007874016f * scale;
        high *= 0.007874016f;
        alignas(16) simd::Mtx view;
        float axes[3][3];
        for (int a = 0; a < 3; a++)
            for (int k = 0; k < 3; k++) axes[a][k] = (a == 1 ? high : wide) * float(s8(get8(item + 0x0C + 3 * a + k)));
        for (int r = 0; r < 3; r++)
            for (int a = 0; a < 3; a++) view.m[r][a] = w[r][0] * axes[a][0] + w[r][1] * axes[a][1] + w[r][2] * axes[a][2];
        view.m[0][3] = px, view.m[1][3] = py, view.m[2][3] = depth;
        const float step = (i >= fixed ? 200.f : 600.f) * gfx::detail();  // what each level of detail is for
        const s32 levels = get8(models + 0x18 * model + 0x14), level = std::clamp(s32(depth * (-1.f / step)), 0, levels - 1);
        const float edge = float(level) * -step;
        const float gone = level && depth > edge - 50.f ? (depth - (edge - 50.f)) / 50.f : 0.f;  // how much of this level the one before has taken over
        const float older = level && depth > edge - 100.f ? std::min((depth - (edge - 100.f)) / 50.f, 1.f) : 0.f;
        const u32 rgb = get32(item + 0x18) << 8;
        const auto draw = [&](s32 of, float part) {
            const u32 a = u32(float(alpha) * part) & 255;
            if (!a) return;
            if (s_treeCount == kTrees) treesDraw(c, models);
            StaticPlace& p = s_trees[s_treeCount];
            p.place = view, p.color = rgb | a;
            s_treeKeys[s_treeCount] = (a < 255) << 23 | (a < 255 ? 3 - of : 0) << 21 | model << 12 | u32(of) << 10 | (rgb != 0xFFFFFF00) << 9 | s_treeCount;
            s_treeCount++;
        };
        draw(level, 1.f - gone);
        if (older != 0.f) draw(level - 1, older);
    }
    treesDraw(c, models);
}

// --- the large asteroids (decomp/src/Game/RocksDraw.cpp) ----------------------------------------------
namespace {
struct RockRay {
    float radius;
    float at[3], line[3], by[3];  // where it begins, all of its way, and 1 / that
    float square;                 // the way's length, squared
    u32 own;                      // the rock whose own way it is
    float radii[32];

    bool clip(int i, float middle, float half, float& first, float& last) const {  // as TreeRay's
        const float d = middle - at[i];
        if (line[i] == 0.f) return std::fabs(d) <= half;
        const float a = (d + half) * by[i], b = (d - half) * by[i];
        first = std::max(first, std::min(a, b)), last = std::min(last, std::max(a, b));
        return first <= last;
    }
    bool touches(u32 rock, float reach) const {  // the ball around it: by where on the line it is nearest
        float to[3], along = 0.f, far = 0.f;
        for (int i = 0; i < 3; i++) to[i] = getf(rock + 4 * i) - at[i], along += to[i] * line[i];
        const float t = along <= 0.f ? 0.f : along >= square ? 1.f : along / square;
        for (int i = 0; i < 3; i++) to[i] -= t * line[i], far += to[i] * to[i];
        return far <= reach * reach;
    }
    // whether it comes near any rock
    bool node(u32 n, float x, float y, float z, float size) {
        if (!n) return false;
        if (get8(n)) {
            const float half = .5f * size, reach = half + radius + .1f;
            bool in[3][2];  // which of the two halves each way the line comes through at all
            float first[3][2], last[3][2];
            const float mid[3] = {x, y, z};
            for (int i = 0; i < 3; i++)
                for (int k = 0; k < 2; k++) {
                    first[i][k] = 0.f, last[i][k] = 1.f;
                    in[i][k] = clip(i, k ? mid[i] - half : mid[i] + half, reach, first[i][k], last[i][k]);
                }
            for (u32 i = 0; i < 8; i++) {
                const u32 kx = i >> 2, ky = i >> 1 & 1, kz = i & 1;
                if (!in[0][kx] || !in[1][ky] || !in[2][kz]) continue;
                if (std::max(std::max(first[0][kx], first[1][ky]), first[2][kz]) > std::min(std::min(last[0][kx], last[1][ky]), last[2][kz])) continue;
                if (node(get32(n + 4 + 4 * i), kx ? x - half : x + half, ky ? y - half : y + half, kz ? z - half : z + half, half)) return true;
            }
            return false;
        }
        const u32 count = get16(n + 0x18), numbers = get32(n + 4), rocks = get32(get32(0x80095F48));
        for (u32 i = 0; i < count; i++) {
            const u32 number = get32(numbers + 4 * i), rock = rocks + 0x14 * number;
            if (number != own && touches(rock, .801f * getf(rock + 12) * radii[get8(rock + 0x11) & 31] + radius + .2f)) return true;
        }
        return false;
    }
};
void rockRadii(u32 field, float* radii) {
    const u32 kinds = get32(field + 12), count = std::min(get8(field + 0x1D), 32u);
    for (u32 i = 0; i < 32; i++) radii[i] = i < count ? getf(kinds + 0x24 * i + 0x14) : 1e9f;
}
}  // namespace

// RockNodeTrace (field, from, way, length, out, node, middle, found; radius, half): nearly all lines hit none
void hle_RockNodeTrace(Ctx& c) {
    const u32 node = c.r[8], from = c.r[4], way = c.r[5], middle = c.r[9];
    if (!node) return;
    RockRay ray;
    ray.radius = float(c.f[1]);
    const float length = getf(c.r[6]);
    for (int i = 0; i < 3; i++) {
        ray.at[i] = getf(from + 4 * i), ray.line[i] = getf(way + 4 * i) * length;
        ray.by[i] = ray.line[i] != 0.f ? 1.f / ray.line[i] : 0.f;
    }
    ray.square = ray.line[0] * ray.line[0] + ray.line[1] * ray.line[1] + ray.line[2] * ray.line[2];
    ray.own = get32(c.r[3] + 0x24);
    rockRadii(c.r[3], ray.radii);
    if (ray.node(node, getf(middle), getf(middle + 4), getf(middle + 8), float(c.f[2]))) ORIG(RockNodeTrace)(c);
}

// RockFieldDraw (field, camera): a level has thousands of them
void hle_RockFieldDraw(Ctx& c) {
    const u32 field = c.r[3], camera = c.r[4];
    const s32 count = s32(get32(field + 0x20));
    const u32 rocks = get32(field), motions = get32(field + 4), kinds = get32(field + 12);
    float m[3][4], radii[32];
    for (int i = 0; i < 12; i++) m[i / 4][i % 4] = getf(camera + 0x74 + 4 * i);
    rockRadii(field, radii);
    putArg(c, 1, .5f * getf(camera + 0x130)), call(c, 0x80053800);
    const float wide = float(c.f[1]);
    putArg(c, 1, 0.008726646f * getf(camera + 0x134)), call(c, 0x80053800);
    const float high = float(c.f[1]), farther = getf(camera + 0x128), ahead = 64.f * getf(0x80095D78);  // (64 frames)
    // how far any of them moves in that time: looked up anew every 32 frames, since it lies apart
    static float s_most = 0.f;
    static u32 s_turn = 0, s_of = 0;
    if (!(s_turn++ & 31) || s_of != motions) {
        s_of = motions, s_most = 0.f;
        for (s32 i = 0; i < count; i++) s_most = std::max(s_most, getf(motions + 0x48 * i + 0x40));
    }
    const Frame frame(c, 0x40);
    const u32 view = frame.room();
    for (s32 i = 0; i < count; i++) {
        const u32 rock = rocks + 0x14 * i;
        simd::near(at(rock + 128));
        const u32 what = get32(rock + 0x10);  // state, kind, in view, alpha
        if (!(what >> 24)) continue;
        const float x = getf(rock), y = getf(rock + 4), z = getf(rock + 8);
        float pos[3];
        for (int k = 0; k < 3; k++) pos[k] = m[k][0] * x + m[k][1] * y + m[k][2] * z + m[k][3];
        if (pos[0] * pos[0] + pos[1] * pos[1] + pos[2] * pos[2] < 90100.f) {  // it may fly past with a sound: as the game does it
            const u32 motion = motions + 0x48 * i;
            put32(field, rock), put32(field + 4, motion), put32(field + 0x20, 1);
            c.r[3] = field, c.r[4] = camera;
            ORIG(RockFieldDraw)(c);
            put32(field, rocks), put32(field + 4, motions), put32(field + 0x20, u32(count));
            continue;
        }
        const u32 kind = what >> 16 & 0xFF;
        const float scale = getf(rock + 12), own = scale * radii[kind & 31];
        const bool inView = [&] {
            float size = own + ahead * s_most;
            for (int exact = 0; exact < 2; exact++) {
                if (pos[2] >= size || pos[2] < -(farther + size)) return false;
                const float depth = std::fabs(pos[2]);
                if (std::max(std::fabs(pos[0]) - size, 0.f) > wide * depth || std::max(std::fabs(pos[1]) - size, 0.f) > high * depth) return false;
                if (!exact) size = own + ahead * getf(motions + 0x48 * i + 0x40);
            }
            return true;
        }();
        if (inView != bool(what & 0xFF00)) g_base[rock + 0x12] = inView;
        if (!inView) continue;
        const u32 motion = motions + 0x48 * i;
        const float end = -(farther - (own + ahead * getf(motion + 0x40)));
        if (!(pos[2] >= end)) continue;
        const float full = 160.f + end;
        const float alpha = float(pos[2] < full ? u8(s32(255.f * (pos[2] - end) / (full - end))) : 255);
        for (int k = 0; k < 3; k++) {
            for (int a = 0; a < 3; a++) {
                const u32 axis = motion + 12 + 12 * a;
                putf(view + 16 * k + 4 * a, scale * (m[k][0] * getf(axis) + m[k][1] * getf(axis + 4) + m[k][2] * getf(axis + 8)));
            }
            putf(view + 16 * k + 12, pos[k]);
        }
        // a model for each 1000 units; around where one takes over from another both are drawn, each a little clear
        const s32 models = s32(get8(kinds + 0x24 * kind + 0x1B));
        const s32 level = std::max(std::min(s32(-.001f * pos[2]), models - 1), 0);
        const float edge = -1000.f * float(level), clear = level && pos[2] > edge - 200.f ? (pos[2] - (edge - 200.f)) / 200.f : 0.f;
        const float nearer = level > 0 && pos[2] > edge - 400.f ? std::min((pos[2] - (edge - 400.f)) / 200.f, 1.f) : 0.f;
        const auto draw = [&](s32 of, float a) {
            const u32 model = get32(kinds + 0x24 * kind + 4 * of);
            call(c, 0x7FC10994, model, u32(s32(a)) & 0xFF);
            call(c, 0x7FC12164, model, view, 0, 0x20080);
        };
        if (clear != 0.f && nearer != 0.f) draw(level - 1, alpha * nearer);
        draw(level, alpha * (1.f - clear));
        if (clear == 0.f && nearer != 0.f) draw(level - 1, alpha * nearer);
    }
}

// QuadNodeHit (node, from, way; radius): whether a line, or a ball going along it, comes over a square
void hle_QuadNodeHit(Ctx& c) {
    const u32 node = c.r[3], from = c.r[4], way = c.r[5];
    const float r = float(c.f[1]);
    for (const u32 k : {0u, 8u}) {  // both ends on the same side of it
        const float a = getf(from + k), b = a + getf(way + k);
        if (std::max(a, b) + r < getf(node + 0x14 + k) || std::min(a, b) - r > getf(node + 0x20 + k)) {
            c.r[3] = 0;
            return;
        }
    }
    if (r == 0.f) c.r[3] = 1;
    else ORIG(QuadNodeHit)(c);
}

// --- lights (decomp/src/Engine/PointLights.cpp) -------------------------------------------------------
// fn_7FD2F26C (middle; radius): the suns, and the lights that reach a ball, for the chip
void hle_LightsChoose(Ctx& c) {
    enum { kDirectional = 1, kPoint = 2, kCone = 3, kSun = 1 };
    const u32 middle = c.r[3], sets = get32(0x8009619C), sent = 0x7FE05FF4;
    const s32 count = s32(get32(0x800961D0)), most = s32(get32(0x800961B4));
    const float x = getf(middle), y = getf(middle + 4), z = getf(middle + 8), radius = float(c.f[1]);
    u32 lights = 0, points = 0;
    s32 n = 0;
    put32(0x800961B0, ~0u);
    for (s32 i = 0; i < count; i++) {
        const u32 light = 0x7FE06004 + 0x50 * get8(0x7FE0B004 + i);
        if (!(get32(light + 8) & sets)) continue;
        const u32 kind = get32(light);
        if (kind == kPoint || kind == kCone) {
            const float dx = x - getf(light + 0x1C), dy = y - getf(light + 0x20), dz = z - getf(light + 0x24), reach = radius + 3.5f * getf(light + 0x40);
            if (dx * dx + dy * dy + dz * dz >= reach * reach) continue;
            points |= 1u << n;
        } else if (kind == kDirectional) {
            if (get32(light + 4) & kSun) put32(0x800961B0, u32(n));
        } else {
            continue;
        }
        lights |= 1u << n;
        const u32 index = get16(light + 12);
        if (index != get16(sent + 2 * n)) {
            call(c, 0x800343D0, index, 1u << n);
            wr16(sent + 2 * n, index);
        }
        if (++n >= most) break;
    }
    put32(0x800961A8, lights), put32(0x800961AC, points);
    call(c, 0x7FD2A4A0);
}

// --- the Death Stars' ground (decomp/src/Engine/TileTerrain.cpp) --------------------------------------
// TerrainPrepare (camera, patch, light, place, normal, near squared, scale): where tiles become squares and towers
// take simpler models, by gfx::detail()
void hle_TerrainPrepare(Ctx& c) {
    const u32 nearAt = c.r[8], scaleAt = c.r[9];
    ORIG(TerrainPrepare)(c);
    const float k = gfx::detail(), square = k * k;
    if (square != 1.f) putf(nearAt, getf(nearAt) * square), putf(scaleAt, getf(scaleAt) / square);
    constexpr u32 kFades = 0x7FDF5D38, kWords = 18;
    static float own[kWords], now[kWords];
    static float s_of = 1.f;
    bool mine = true;
    for (u32 i = 0; i < kWords; i++) mine = mine && getf(kFades + 4 * i) == now[i];
    if (mine && s_of == k) return;
    if (!mine)
        for (u32 i = 0; i < kWords; i++) own[i] = getf(kFades + 4 * i);
    s_of = k;
    for (u32 i = 0; i < kWords; i++) putf(kFades + 4 * i, now[i] = i % 3 == 2 ? own[i] / square : own[i] * square);
}

}  // namespace rt
