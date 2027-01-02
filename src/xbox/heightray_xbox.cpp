// Rays and balls against the ground's heights (decomp/src/Game/HeightRay.cpp): the heights are looked up here, and only where
// the ray comes near the ground does the game's own function see to a cell. Shots, ships and walkers ask some hundred times a frame.
#include <string.h>

#include <algorithm>
#include <cmath>

#include "gen.h"
#include "guest_xbox.h"
#include "simd_xbox.h"

namespace rt {
namespace {

struct Heights {  // HeightTerrain
    enum { kOutside = 0x80 };
    const u8* const t;
    const s8* const full;
    const s32 stride, firstX, firstZ;
    explicit Heights(u32 terrain)
        : t(at(terrain)), full(reinterpret_cast<const s8*>(at(get32(terrain + 0x90)))), stride(s32(get16(terrain + 0x30))),
          firstX(s32(get16(terrain + 0x38)) * 8), firstZ(s32(get16(terrain + 0x3A)) * 8) {}
    s32 half(u32 at) const { return s32(t[at] << 8 | t[at + 1]); }
    bool levels(s32 column, s32 row, s32& a, s32& b) const {
        if (u32(column + 0x80) >= 0x1E0 || u32(row + 0x80) >= 0x1E0) return false;
        a = t[0x138 + 0x80 + column], b = t[0x298 + 0x80 + row];
        return true;
    }
    s32 operator()(s32 x, s32 z) const {  // HeightAt
        s32 a = 0, b = 0, column = x >> 3, row = z >> 3;
        bool on = levels(column, row, a, b);
        if (on && !(a | b)) return full[(x - firstX) + stride * (z - firstZ)];
        if (!on || (a | b) & kOutside) {
            const s32 columns = half(0x34), rows = half(0x36);
            x = std::clamp(x, 0, columns * 8), z = std::clamp(z, 0, rows * 8);
            column = std::min(std::max(column, 0), columns - 1), row = std::min(std::max(row, 0), rows - 1);
            on = levels(column, row, a, b);
            if (!on || (a | b) & kOutside) return -0x80;
            if (!(a | b)) return full[(x - firstX) + stride * (z - firstZ)];
        }
        const s32 level = std::max(a, b), number = level >> 5, piece = level >> 3 & 3;
        const u32 of = 0x94 + 0x28 * u32(number);  // HeightLevel
        x -= t[of + piece] * 8, z -= t[of + 4 + piece] * 8;
        const s32 wide = half(of + 8 + 2 * u32(piece));
        const s8* h = reinterpret_cast<const s8*>(g_base + __builtin_bswap32(*reinterpret_cast<const u32*>(t + of + 0x18 + 4 * piece)));
        const s32 shift = number + 1, mask = (1 << shift) - 1, finer = 7 - number;
        h += (x >> shift) + wide * (z >> shift);
        const s32 partX = (x & mask) << finer, partZ = ((z & mask) << finer) - 0x100;
        const s32 low = h[wide], right = h[1];
        if (partX + partZ <= 0) return low - (((h[0] - right) * partX + (h[0] - low) * partZ) >> 8);
        return low - (((low - h[wide + 1]) * partX + (right - h[wide + 1]) * partZ) >> 8);
    }
};

}  // namespace

// HeightRayCell (terrain, ray, way, column, row, side in, side out, hit; part, height out, height in)
void hle_HeightRayCell(Ctx& c) {
    const Heights h(c.r[3]);
    const s32 x = s32(c.r[6]), z = s32(c.r[7]);
    const s32 top = std::max(std::max(h(x, z), h(x + 1, z)), std::max(h(x, z + 1), h(x + 1, z + 1)));
    if (std::min(float(c.f[2]), float(c.f[3])) > float(top)) c.r[3] = 0;
    else ORIG(HeightRayCell)(c);
}

// HeightSphereRayBlock (terrain, block, from, way, hit; size of a cell, length, radius)
void hle_HeightSphereRayBlock(Ctx& c) {
    const u32 terrain = c.r[3], block = c.r[4], from = c.r[5], way = c.r[6], hit = c.r[7];
    const float size = float(c.f[1]), length = float(c.f[2]), radius = float(c.f[3]), step = getf(terrain + 0x28);
    const s32 firstX = s32(get32(block + 4)) * 8, firstZ = s32(get32(block + 8)) * 8;
    // what the ball comes over on its way, a little more
    float low[3], high[3];
    for (u32 i = 0; i < 3; i++) {
        const float a = getf(from + 4 * i), b = a + getf(way + 4 * i) * length, more = radius * 1.001f + .01f + .00001f * std::fabs(a);
        low[i] = std::min(a, b) - more, high[i] = std::max(a, b) + more;
    }
    const float by = 1.f / size;
    const s32 x0 = std::max(firstX, s32(std::floor(std::max(low[0] * by, -1e6f)))), x1 = std::min(firstX + 7, s32(std::floor(std::min(high[0] * by, 1e6f))));
    const s32 z0 = std::max(firstZ, s32(std::floor(std::max(low[2] * by, -1e6f)))), z1 = std::min(firstZ + 7, s32(std::floor(std::min(high[2] * by, 1e6f))));
    c.r[3] = 0;
    if (x0 > x1 || z0 > z1) return;
    const Heights h(terrain);
    float y[9][9];
    for (s32 z = z0; z <= z1 + 1; z++)
        for (s32 x = x0; x <= x1 + 1; x++) y[z - z0][x - x0] = step * float(h(x, z));
    struct Tile {
        float part;
        s16 x, z;
    } tiles[64];
    u32 count = 0;
    const Frame frame(c, 0x80);
    const u32 found = frame.room(), box = found + 0x60;  // a RayHit, two corners
    for (s32 z = z0; z <= z1; z++)
        for (s32 x = x0; x <= x1; x++) {
            const float *a = &y[z - z0][x - x0], *b = &y[z - z0 + 1][x - x0];
            const float bottom = std::min(std::min(a[0], a[1]), std::min(b[0], b[1])), top = std::max(std::max(a[0], a[1]), std::max(b[0], b[1]));
            if (bottom > high[1] || top < low[1]) continue;
            const float atX = float(x) * size, atZ = float(z) * size;
            putf(box, atX), putf(box + 4, bottom), putf(box + 8, atZ);
            putf(box + 12, atX + size), putf(box + 16, top), putf(box + 20, atZ + size);
            putArg(c, 1, length), putArg(c, 2, radius);
            if (!(call(c, 0x7FCA8114, from, way, box, box + 12, found) & 0xFF)) continue;
            const float part = getf(found + 0x3C);
            u32 place = 0;
            while (place < count && part > tiles[place].part) place++;
            for (u32 i = count++; i > place; i--) tiles[i] = tiles[i - 1];
            tiles[place] = {part, s16(x), s16(z)};
        }
    putf(found + 0x3C, 1.f);
    bool any = false;
    for (u32 i = 0; i < count; i++) {
        if (getf(hit + 0x3C) <= tiles[i].part) break;
        const s32 x = tiles[i].x, z = tiles[i].z;
        const float *a = &y[z - z0][x - x0], *b = &y[z - z0 + 1][x - x0];
        putArg(c, 1, length), putArg(c, 2, radius), putArg(c, 3, float(x) * size), putArg(c, 4, float(z) * size);
        putArg(c, 5, size), putArg(c, 6, a[0]), putArg(c, 7, a[1]), putArg(c, 8, b[0]);
        putf(c.r[1] + 8, b[1]);
        if (!(call(c, 0x7FCB0614, from, way, found) & 0xFF) || !(getf(found + 0x3C) < getf(hit + 0x3C))) continue;
        memcpy(g_base + hit, at(found), 0x60);
        any = true;
    }
    c.r[3] = any;
}

// HeightGround (height, normal; x, z)
void hle_HeightGround(Ctx& c) {
    const u32 height = c.r[3], normal = c.r[4];
    if (!get32(0x7FDF5E60)) return void(c.r[3] = 0);
    const u32 t = get32(0x7FDF5E64);
    const float x = float(c.f[1]), z = float(c.f[2]);
    const auto grid = [&](u32 row) { return 8.f * (getf(row) * x + getf(row + 8) * z + getf(row + 12)); };
    const float gridX = grid(t + 0x48), gridZ = grid(t + 0x68);
    const s32 column = s32(gridX), row = s32(gridZ);
    const float partX = gridX - float(column), partZ = gridZ - float(row + 1);
    const Heights h(t);
    const s32 right = h(column + 1, row), low = h(column, row + 1);
    const bool first = partX + partZ < 0.f;
    const s32 corner = first ? h(column, row) : h(column + 1, row + 1);
    const float slopeX = float(first ? corner - right : low - corner), slopeZ = float(first ? corner - low : right - corner);
    const float cx = getf(t + 0x24), cy = getf(t + 0x28), cz = getf(t + 0x2C);
    putf(height, getf(t + 4) + (float(low) - (slopeX * partX + slopeZ * partZ)) * cy);
    if (normal) {
        const float n[3] = {slopeX * (cy * cz), cx * cz, slopeZ * (cx * cy)};
        const float by = 1.f / simd::root(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        for (u32 i = 0; i < 3; i++) putf(normal + 4 * i, n[i] * by);
    }
    c.r[3] = 1;
}

}  // namespace rt
