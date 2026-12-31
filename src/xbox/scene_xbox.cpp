// What the game asks of its world many times a frame, written anew for the Pentium III: rays through the trees
// of a level and through the squares that hold its objects, which trees the camera sees, which lights
// reach a model. Here is only what throws out nearly all of it; what remains goes to the game's own functions.
#include <algorithm>
#include <cmath>

#include "gen.h"
#include "guest_xbox.h"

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

// DecorationTreeDraw (tree, camera): those that lie outside the picture are nearly all. The others in the game's own
// function, as many at a time as follow each other
void hle_DecorationTreeDraw(Ctx& c) {
    const u32 tree = c.r[3], camera = c.r[4];
    if (get16(tree + 0x26)) call(c, 0x7FCA46CC, tree, camera + 0x24);  // DecorationTreeFollow
    const float tanX = getf(0x7FDF8088 + 8), tanY = getf(0x7FDF8088 + 12);
    float m[3][4];
    for (int i = 0; i < 12; i++) m[i / 4][i % 4] = getf(camera + 0x74 + 4 * i);
    const s32 count = gets16(tree + 0x20), fixed = gets16(tree + 0x22);
    const u32 items = get32(tree + 0x18), models = get32(tree + 0x1C);
    float radii[256];
    const u32 numModels = std::min(get8(tree + 0x30), 255u);
    for (u32 i = 0; i < numModels; i++) radii[i] = getf(models + 0x18 * i + 0x10);
    const Frame frame(c, 0x40);
    const u32 part = frame.room();  // a tree of some of them
    for (u32 i = 0; i < 0x40; i += 4) put32(part + i, get32(tree + i));
    put32(part + 0x24, 0);  // (without the square around the camera: that has moved)
    s32 first = -1;
    const auto draw = [&](s32 end) {
        if (first < 0) return;
        for (; first < end;) {
            const s32 stop = first < fixed && end > fixed ? fixed : end;
            put32(part + 0x18, items + 0x1C * first);
            put32(part + 0x20, u32(stop - first) << 16 | (first < fixed ? 0x7FFF : 0));
            c.r[3] = part, c.r[4] = camera;
            ORIG(DecorationTreeDraw)(c);
            first = stop;
        }
        first = -1;
    };
    for (s32 i = 0; i < count; i++) {
        const u32 item = items + 0x1C * i;
        const bool seen = [&] {
            if (!get8(item + 0x17)) return false;
            const float x = getf(item), y = getf(item + 4), z = getf(item + 8);
            const float depth = m[2][0] * x + m[2][1] * y + m[2][2] * z + m[2][3];
            // (a little more than the game takes: it looks again)
            const float radius = 1.001f * 0.0078125f * float(get8(item + 0x15)) * radii[get8(item + 0x16)] + .01f;
            if (depth >= radius || depth < (get8(item + 0x18) & 1 ? -1000.f : -4000.f) - radius) return false;
            const float side = std::fabs(m[0][0] * x + m[0][1] * y + m[0][2] * z + m[0][3]) - radius, far = std::fabs(depth);
            if (side > 1.001f * tanX * far) return false;
            return std::fabs(m[1][0] * x + m[1][1] * y + m[1][2] * z + m[1][3]) - radius <= 1.001f * tanY * far;
        }();
        if (!seen) draw(i);
        else if (first < 0) first = i;
    }
    draw(count);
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

}  // namespace rt
