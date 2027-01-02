// Handing the meshes of models to the graphics chip: decomp/src/Engine/MeshDraw.cpp. A frame has up to
// a thousand of them, most with the material of the one before; the game writes some forty commands for
// each. Here what stays the same is left out, and the rest goes to the renderer without the command stream.
#include "gen.h"
#include "hw/gx_fifo.h"
#include "guest_xbox.h"
#include "mesh_xbox.h"
#include "runtime.h"
#include "simd_xbox.h"
#include "table.h"
#include <algorithm>
#include <cmath>

namespace rt {
namespace {

// The same as commands, for when they have to wait their turn behind others
void sendArrays(const gfx::MeshArrays& a) {
    static const u8 kArray[4] = {0, 1, 2, 4};
    for (u32 i = 0; i < 4; i++) {
        if (!a.addr[i]) continue;
        gp8(0x08), gp8(0xA0 | kArray[i]), gp32(a.addr[i] & 0x3FFFFFFF);
        gp8(0x08), gp8(0xB0 | kArray[i]), gp32(a.stride[i]);
    }
}
void sendNormals(const float* from, u32 row, float scale) {
    gp8(0x10), gp32((0x400 + 3 * row) | 8 << 16);
    for (u32 i = 0; i < 9; i++) gp32(fbits(from[i] * scale));
}

void sendRows(u32 at, const float* from) {
    gp8(0x10), gp32(at | 11 << 16);
    for (u32 i = 0; i < 12; i++) gp32(fbits(from[i]));
}

enum : u32 { kPos16 = 1, kNormal16 = 2, kColor16 = 4, kTex16 = 8, kTangents = 0x1000, kMatrices = 0x2000, kColors = 0x4000, kTexCoords = 0x8000 };  // ModelMesh::mFlags

constexpr u32 kBone = 48;  // bytes a matrix of boneMatrices takes
struct Item {  // MeshItem
    u32 ref, alpha;
};
struct Look {  // what the meshes of a call have in common
    u32 color, material, flags, shadow, detail;  // color: where it is, for the material
    double fade;
    bool boned;
    u32 matrices;          // boned: those of boneMatrices
    const float* normals;  // otherwise the model's normals
};

constexpr u32 kDraw = 0x7FE05C18;  // lbl_7FE05C18, the MeshDraw all use

// The next two set up for the chip how vertices are sent, and mostly as it is already. What they came to is kept, to see that
struct Sent {  // what the game believes it has sent
    u32 low, high, type, has;
    void read(u32 gx) { low = get32(gx + 0x14), high = get32(gx + 0x18), type = get32(gx + 0x418), has = get16(gx + 0x41C); }
    bool operator==(const Sent& s) const { return !((low ^ s.low) | (high ^ s.high) | (type ^ s.type) | (has ^ s.has)); }
};
void descriptors(Ctx& c, u32 f) {  // MeshSetDescriptors
    static struct {
        u32 flags;
        Sent is;
    } s_known[32] = {};
    const u32 gx = get32(c.r[13] - 21056);
    auto& k = s_known[(f ^ f >> 11) & 31];
    Sent now;
    now.read(gx);
    if (k.flags == (f | 1u << 16) && k.is == now) return;
    call(c, 0x800322F4);
    if (f & kMatrices) call(c, 0x80031E54, 0, 1);
    call(c, 0x80031E54, 9, f & kPos16 ? 3 : 2);
    call(c, 0x80031E54, f & kTangents ? 25 : 10, f & kNormal16 ? 3 : 2);
    if (f & kColors) call(c, 0x80031E54, 11, f & kColor16 ? 3 : 2);
    if (f & kTexCoords) call(c, 0x80031E54, 13, f & kTex16 ? 3 : 2);
    k.flags = f | 1u << 16, k.is.read(gx);
}
void formats(Ctx& c, u32 batch) {  // MeshSetFormats
    static struct {
        u32 bits, a, b, c;
        u8 strides[3], of;
    } s_known[64] = {};
    const u32 gx = get32(c.r[13] - 21056), count = get8(batch + 0x0B);
    const auto slot = [&](u32 i) -> auto& { return s_known[((get32(batch + 0x0C + 4 * i) ^ i << 27) * 0x9E3779B1u) >> 26]; };
    bool same = true;
    for (u32 i = 0; i < count && same; i++) {
        const auto& k = slot(i);
        same = k.of == i + 1 && k.bits == get32(batch + 0x0C + 4 * i) && k.a == get32(gx + 0x1C + 4 * i) && k.b == get32(gx + 0x3C + 4 * i) && k.c == get32(gx + 0x5C + 4 * i) &&
               k.strides[0] == get8(kDraw + i) && k.strides[1] == get8(kDraw + 8 + i) && k.strides[2] == get8(kDraw + 16 + i);
    }
    if (same) return;
    call(c, 0x7FD28640, kDraw, batch);
    for (u32 i = 0; i < count; i++)
        slot(i) = {get32(batch + 0x0C + 4 * i), get32(gx + 0x1C + 4 * i), get32(gx + 0x3C + 4 * i), get32(gx + 0x5C + 4 * i), {u8(get8(kDraw + i)), u8(get8(kDraw + 8 + i)), u8(get8(kDraw + 16 + i))}, u8(i + 1)};
}
void arraysOf(gfx::MeshArrays& arrays, u32 mesh) {  // where a mesh's vertices are
    const u32 list = get32(mesh + 0x24), format = get8(list) & 7;
    arrays.addr[0] = get32(mesh + 0x10), arrays.stride[0] = get8(kDraw + format);
    arrays.addr[1] = get32(mesh + 0x14), arrays.stride[1] = get8(kDraw + 8 + format);
    arrays.addr[2] = get32(mesh + 0x18), arrays.stride[2] = 4;
    arrays.addr[3] = get32(mesh + 0x1C), arrays.stride[3] = get8(kDraw + 16 + format);
}
// What the game has set goes to the renderer. False: that has to wait its turn, and so has what follows
bool settle(u32 gx, Ctx& c) {
    if (get32(gx + 0x4F0)) call(c, 0x800330A4);
    wr16(gx + 2, 0);
    gxFlushGatherPipe();
    return gxDirect();
}

// How long the game wants a material's normals: what its function comes to
float scaleOf(u32 material) { return getf(material + 0x28) * getf(get32(0x80096200) + 0x1E0); }

// Everything the game's own function for a material (fn_7FD34F94) looks at; 0: one that is not kept
u64 lookKey(const Look& l, u32 colors, bool fog, u32 meshFlags, u32 format) {
    const u32 kind = get32(l.material + 0x10), textures = get32(l.material + 0x30);
    const u32 renderer = get32(0x80096200), state = get32(0x80096208), mainLight = get8(0x80096191);
    if (kind > 27 || textures > 4 || get32(state + 0xE4)) return 0;  // (mReflection)
    if (kind >= 24 && mainLight && get8(renderer + 0x190)) return 0;  // (it would send that light first)
    const u32 shadow = l.shadow && get8(l.shadow + 0xF0) ? l.shadow : 0;
    if (shadow && get8(shadow + 0xF1) < 254) return 0;  // (its strength: a constant of its own)
    u64 h = l.material;
    const auto mix = [&](u32 v) { h = (h << 5 | h >> 59) * 0x85EBCA77C2B2AE3Dull + v; };
    const u32* const m = reinterpret_cast<const u32*>(at(l.material));
    for (u32 i = 4; i < 13; i++) mix(m[i]);
    for (u32 t = 0; t < textures; t++)
        for (u32 i = 13 + 13 * t, k = 0; k < 13; k++)
            if (k != 9) mix(m[i + k]);  // (that one is when it was used last, for the cache of textures)
    mix(m[0x41]), mix(m[0x42]), mix(m[0x43]);
    const u32 color = get32(l.color);
    mix(u32((color & 255) < 255) | u32(color >> 8 != 0xFFFFFF) << 1), mix(shadow), mix(fbits(float(l.fade))), mix(l.detail | colors << 8 | u32(fog) << 9 | u32(l.boned) << 10 | mainLight << 11), mix(meshFlags);
    mix(get32(renderer + 0x6C)), mix(get8(renderer + 0x74) | get8(renderer + 0x1D4) << 8);
    const u32 weather = get32(0x80096180), lights = get32(0x800961A0);
    mix(get32(weather)), mix(get32(weather + 4)), mix(getf(weather + 0xAC) > 0.f), mix(lights), mix(get32(lights + 8));
    mix(get32(0x800961A8)), mix(get32(0x800961AC)), mix(get32(0x800961B0)), mix(get32(0x8009619C));
    return gfx::lookAmbient(h, format, get32(0x800961A8) | 0x80) | 1;
}

// The matrix of highlights (fn_7FD2F7F0) turns the way halfway to the sun toward the camera: that part is the same for
// all materials of a frame, which only have it larger or smaller
const gfx::Shine& shineOf(Ctx& c, u32 material) {
    static gfx::Shine s;
    static u32 sun[3] = {~0u, ~0u, ~0u};
    const u32 from = get32(0x800961A0) + 0x1C;
    if (sun[0] != get32(from) || sun[1] != get32(from + 4) || sun[2] != get32(from + 8)) {
        for (u32 i = 0; i < 3; i++) sun[i] = get32(from + 4 * i);
        const Frame frame(c);
        c.f[1] = c.ps1[1] = 0.5;
        call(c, 0x7FD2F7F0, frame.room(), from);
        constexpr float kThen = 1.5f + 2.f * (-.65f + 1.9f * .5f);
        for (u32 r = 0; r < 3; r++)
            for (u32 k = 0; k < 3; k++) s.turn[3 * r + k] = getf(frame.room() + 16 * r + 4 * k) * (1.f / kThen);
    }
    s.scale = 1.5f + 2.f * (-.65f + 1.9f * std::clamp(getf(material + 0x20), 0.f, 1.f));
    s.texel = getf(get32(0x80096208) + 0xE0);
    return s;
}

void meshesDraw(Ctx& c, const Item* item, u32 count, const Look& l) {
    const u32 gx = get32(c.r[13] - 21056);
    const bool fog = l.flags & 0x100 && get32(get32(0x80096180)) == 1;
    u32 vertexFlags = 0xFFFF, lastAlpha = ~0u, lastColors = ~0u;
    float scale = 0.f, sentScale = 0.f;
    bool settled = false, direct = false;  // (nothing of the game's is on its way; and the chip takes what comes)
    u64 look = 0;                          // to be kept
    u32 wanted = 0;
    u32 format = 0;
    bool kept = false;                     // drawn with one that was: the game has not set anything up
    gfx::MeshArrays arrays{};
    for (const Item* const end = item + count; item < end; item++) {
        const u32 mesh = get32(item->ref + 4), f = get16(mesh + 4);
        if (item + 1 < end) {
            const u32 next = get32(item[1].ref + 4);
            simd::ahead(at(next)), simd::ahead(at(next + 32));
        }
        const u32 list = get32(mesh + 0x24);
        if (kept && (vertexFlags != f || format != (get8(list) & 7u))) lastAlpha = ~0u;
        if (vertexFlags != f) {
            vertexFlags = f;
            settled = false;
            descriptors(c, f);
        }
        const u32 colors = f & kColors ? 1 : 0;
        if (!(l.flags & 8) && (item->alpha != lastAlpha || colors != lastColors)) {  // (kMeshNoMaterial: it is set already)
            lastAlpha = item->alpha, lastColors = colors;
            settled = false;
            wr8(l.color + 3, item->alpha);
            gfx::lookEnd();
            look = 0;
            direct = settle(gx, c);
            format = get8(list) & 7;
            if (direct) look = lookKey(l, colors, fog, f, format);
            kept = look && gfx::lookStart(look, scale, wanted, get32(l.color), shineOf(c, l.material), l.shadow);
            const u32 wants = get32(0x80096208) + 4;  // RenderState::mWanted
            if (kept) {
                look = 0, settled = true;
                scale = scaleOf(l.material);
                if (wanted) wr16(wants, u16(get16(wants) | wanted));
            } else {
                const u32 before = get16(wants);
                wr16(wants, 0);
                c.f[1] = l.fade, c.ps1[1] = l.fade;
                call(c, 0x7FD34F94, l.material, l.color, colors, l.shadow, l.detail, fog);
                scale = float(c.f[1]);
                wanted = get16(wants);
                wr16(wants, u16(before | wanted));
            }
        }
        if (!settled) {
            gfx::lookEnd();
            settled = true;
            if (l.boned && get32(gx + 0x80) & 0x3F) call(c, 0x8003785C, 0);  // which matrix (vertices with one of their own do not ask)
            direct = settle(gx, c);
        }
        arraysOf(arrays, mesh);
        direct ? gfx::meshArrays(arrays) : sendArrays(arrays);
        if (look && direct) gfx::lookMake(look, scale, wanted, get32(l.color), list);
        look = 0;
        // the matrices
        if (l.boned) {
            const u32 bones = get16(mesh), table = get32(mesh + 0x0C);
            u32 bone = get16(item->ref + 8);
            const float* own = nullptr;
            for (u32 k = 0; k < std::max(bones, 1u); k++) {
                if (bones) bone = get16(table + 2 * k);
                own = reinterpret_cast<const float*>(at(l.matrices + kBone * bone));
                const float by = simd::rootEstimate(own[0] * own[0] + own[4] * own[4] + own[8] * own[8]) * (scale != 0.f ? scale : 1.f);
                const float normals[9] = {own[0], own[1], own[2], own[4], own[5], own[6], own[8], own[9], own[10]};
                direct ? gfx::meshRows(12 * k, own, 12) : sendRows(12 * k, own);
                direct ? gfx::meshNormals(3 * k, normals, by) : sendNormals(normals, 3 * k, by);
            }
            const float turn[12] = {own[0], own[1], own[2], 0.f, own[4], own[5], own[6], 0.f, own[8], own[9], own[10], 0.f};
            direct ? gfx::meshRows(120, turn, 12) : sendRows(120, turn);
        } else if (sentScale != scale) {
            sentScale = scale;
            direct ? gfx::meshNormals(0, l.normals, scale) : sendNormals(l.normals, 0, scale);
        }
        const u32 size = get32(mesh + 0x28);
        if (direct) gfx::meshList(list, size);
        else gp8(0x40), gp32(list), gp32(size);
    }
    gfx::lookEnd();
}


constexpr u32 kItems = 1024;
Item s_items[kItems], s_lateItems[512];
struct Late {  // LatePiece
    u32 batch, piece;
    const Item* items;
    u32 count;
} s_late[129];

// A model's place, or that of a bone in it, and the planes at the sides of the picture as they lie there
struct alignas(16) Placed {
    simd::Mtx place;
    float x[4], y[4], z[4], w[4];  // of the four planes; w: less their distance
};
struct alignas(16) Sides {
    float x[4], y[4], z[4], w[4];
    float farthest;
};
void sidesLoad(Sides& s) {  // lbl_7FE05C54, a Frustum
    for (u32 i = 0; i < 4; i++) {
        const u32 p = 0x7FE05C54 + 16 * (2 + i);
        s.x[i] = getf(p), s.y[i] = getf(p + 4), s.z[i] = getf(p + 8), s.w[i] = getf(p + 12);
    }
    s.farthest = getf(0x7FE05C54 + 0x64);
}
void placedSides(Placed& p, const Sides& s) {
    const __m128 x = _mm_load_ps(s.x), y = _mm_load_ps(s.y), z = _mm_load_ps(s.z);
    const auto along = [&](int k) {
        return _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, _mm_set1_ps(p.place.m[0][k])), _mm_mul_ps(y, _mm_set1_ps(p.place.m[1][k]))),
                          _mm_mul_ps(z, _mm_set1_ps(p.place.m[2][k])));
    };
    _mm_store_ps(p.x, along(0)), _mm_store_ps(p.y, along(1)), _mm_store_ps(p.z, along(2));
    _mm_store_ps(p.w, _mm_sub_ps(along(3), _mm_load_ps(s.w)));
}
// FrustumSeesMesh: the sphere around it and its box, both against the sides and the far end
bool sees(const Placed& p, const Sides& s, u32 bounds) {
    if (!bounds) return true;
    alignas(16) float b[16];
    for (u32 i = 0; i < 4; i++) simd::turn16(b + 4 * i, at(bounds) + 16 * i);
    simd::done();
    const auto& m = p.place.m;
    const float rx = b[3] * m[0][0], ry = b[3] * m[1][0], rz = b[3] * m[2][0];
    const __m128 px = _mm_load_ps(p.x), py = _mm_load_ps(p.y), pz = _mm_load_ps(p.z), pw = _mm_load_ps(p.w);
    const auto along = [&](const float* v) {
        return _mm_add_ps(_mm_add_ps(_mm_mul_ps(px, _mm_set1_ps(v[0])), _mm_mul_ps(py, _mm_set1_ps(v[1]))), _mm_mul_ps(pz, _mm_set1_ps(v[2])));
    };
    const auto depth = [&](const float* v) { return m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2] + m[2][3]; };
    if (depth(b) < s.farthest) return false;
    const float radius = 1.01f * simd::root(rx * rx + ry * ry + rz * rz);
    if (_mm_movemask_ps(_mm_add_ps(_mm_add_ps(along(b), pw), _mm_set1_ps(radius)))) return false;
    if (depth(b + 4) < s.farthest) return false;
    alignas(16) static const u32 kSize[4] = {0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF};
    const __m128 size = _mm_load_ps(reinterpret_cast<const float*>(kSize));
    const __m128 reach = _mm_add_ps(_mm_add_ps(_mm_and_ps(along(b + 7), size), _mm_and_ps(along(b + 10), size)), _mm_and_ps(along(b + 13), size));
    return !_mm_movemask_ps(_mm_add_ps(_mm_add_ps(along(b + 4), pw), reach));
}

// The matrices a skin's bones are drawn with (MatrixQueueSkin, MatrixQueueAdd), in this processor's order:
// only where each is, 48 bytes; its normals and the matrix for coordinates made from them follow from that
inline void bonePut(float* out, const simd::Mtx& m) {
    for (u32 i = 0; i < 3; i++) _mm_storeu_ps(out + 4 * i, _mm_load_ps(m.m[i]));
}
void boneMatrices(u32 to, u32 geometry, const simd::Mtx& place, u32 bones) {
    const u32 binds = get32(geometry);
    simd::Mtx at0, at1, a, b, mixed;
    for (u32 skin = geometry + 0x28; skin; skin = get32(skin)) {
        const u32 bone = get16(skin + 4), bind = get16(skin + 6), count = get16(skin + 10);
        const simd::Mtx* own = &place;
        if (bone) {
            simd::load(a, at(bones + 48 * (bone - 1)));
            simd::done();
            simd::multiply(at0, place, a);
            own = &at0;
        }
        if (!count) {
            bonePut(reinterpret_cast<float*>(g_base + to), *own);
            to += kBone;
            continue;
        }
        const simd::Mtx* from = own;
        if (bind != 0xFFFF) {
            simd::load(b, at(binds + 48 * bind));
            simd::done();
            simd::multiply(at1, *own, b);
            from = &at1;
        }
        for (u32 i = 0, one = skin + 12; i < count; i++, one += 8, to += kBone) {
            simd::ahead(at(to + 2 * kBone));
            const u32 weights = get16(one + 2);
            float* const out = reinterpret_cast<float*>(g_base + to);
            if (!weights) {
                bonePut(out, *own);
                continue;
            }
            u32 w = get32(one + 4);
            simd::Mtx part;
            for (u32 n = 0; n < weights; n++, w += 8) {
                simd::load(a, at(bones + 48 * (get16(w) - 1)));
                simd::load(b, at(binds + 48 * get16(w + 2)));
                simd::done();
                if (weights == 1) {
                    simd::multiply(mixed, a, b);
                    break;
                }
                simd::multiply(part, a, b);
                const __m128 weight = _mm_set1_ps(getf(w + 4));
                for (u32 r = 0; r < 3; r++) {
                    const __m128 v = _mm_mul_ps(_mm_load_ps(part.m[r]), weight);
                    _mm_store_ps(mixed.m[r], n ? _mm_add_ps(_mm_load_ps(mixed.m[r]), v) : v);
                }
            }
            simd::multiply(part, *from, mixed);
            bonePut(out, part);
        }
    }
}

}  // namespace

// MeshesDraw (draw, items, count, color, material, boned, normals, normalStride; flags, shadow, detail, fade):
// what still calls it for models without bones (boned ones come from ModelBodyDraw below alone)
void hle_MeshesDraw(Ctx& c) {
    const u32 count = c.r[5], sp = c.r[1];
    if (c.r[3] != kDraw || c.r[8] & 0xFF || count > kItems) return ORIG(MeshesDraw)(c);
    for (u32 i = 0; i < count; i++) s_items[i] = {get32(c.r[4] + 8 * i), get8(c.r[4] + 8 * i + 4)};
    float normals[9];
    for (u32 i = 0; i < 9; i++) normals[i] = getf(kDraw + 0x18 + 4 * i);
    const Look l{c.r[6], c.r[7], get32(sp + 8), get32(sp + 12), get32(sp + 16), c.f[1], false, 0, normals};
    const Frame frame(c);
    meshesDraw(c, s_items, count, l);
}

// fn_7FD25E08 (body, place, clear, flags, shadow, detail, pass; depth, fade): decomp/src/Engine/ModelBody.cpp
void hle_ModelBodyDraw(Ctx& c) {
    enum : u32 { kFlat = 1, kNoLights = 2, kX4 = 4, kNoMaterial = 8, kFarthest = 0x10, kNearest = 0x20, kAllMeshes = 0x40, kNow = 0x80, kFixedDetail = 0x200, kOnlyFading = 0x400 };
    const u32 body = c.r[3], placeAt = c.r[4], shadow = c.r[7], detail = c.r[8], pass = c.r[9];
    const bool clear = c.r[5] & 0xFF;
    const double depth = c.f[1], fade = float(s32(c.f[2] * 16. + .5)) / 16.f;  // (in steps: more meshes then share their looks)
    u32 flags = c.r[6];
    if (!get32(body + 0x150)) return;
    const u32 geometry = get32(get32(body + 0x150));
    if (!get16(geometry + 0x26)) return;
    const u32 solid = get32(geometry + 4), seeThrough = get32(geometry + 8), alpha = get8(body + 0x186 + 3);
    const Frame frame(c);
    const auto queue = [&](bool second, u32 how) {
        c.f[1] = c.ps1[1] = depth, c.f[2] = c.ps1[2] = fade;
        call(c, 0x7FD24484, body, placeAt, second, how, detail, shadow);
    };
    if (!(flags & kNow) && pass == 0) {
        if (clear) return queue(true, flags);
        if (alpha < 255) {
            if (solid) queue(false, flags);
            if (seeThrough) queue(true, flags);
            return;
        }
        if (seeThrough) queue(true, flags);
    }
    u32 batch = clear ? seeThrough : solid;
    if (!batch) return;
    if (!get16(geometry + 0x20) && !(flags & kX4)) flags |= kFlat;
    alignas(16) Placed model, part;
    simd::load(model.place, at(placeAt));
    simd::done();
    const auto moved = [](const simd::Mtx& m, u32 v, int row) {
        return m.m[row][0] * getf(v) + m.m[row][1] * getf(v + 4) + m.m[row][2] * getf(v + 8) + m.m[row][3];
    };
    if (!(flags & kNoMaterial)) {
        call(c, 0x7FD34A78);
        if (!(flags & kNoLights)) {
            const u32 sphere = get32(geometry + 0x10), center = frame.room();
            for (int i = 0; i < 3; i++) putf(center + 4 * i, moved(model.place, sphere, i));
            c.f[1] = c.ps1[1] = getf(sphere + 12);
            call(c, 0x7FD2F26C, center);
        }
    }

    const u32 bones = get32(body + 0x14C), now = get32(0x800960FC);
    u32 matrices = get32(body + 0x158 + 4 * pass);
    if (get32(body + 0x16C + 4 * pass) != now) {
        matrices = call(c, 0x7FD27618, (kBone * get16(geometry + 0x22) + 31) & ~31u);  // FrameMemoryTake
        put32(body + 0x158 + 4 * pass, matrices);
        if (!matrices) return;
        boneMatrices(matrices, geometry, model.place, bones);
        put32(body + 0x16C + 4 * pass, now);
    } else if (!matrices) {
        return;
    }
    const u32 color = frame.room() + 16, materials = get32(body + 0x144) + 8;
    for (u32 i = 0; i < 3; i++) wr8(color + i, get8(body + 0x186 + i));
    Look look{color, 0, flags, shadow, detail, fade, true, matrices, nullptr};

    Sides sides;
    u32 partBone = 0;  // what part is of
    if (!(flags & kFlat)) {
        sidesLoad(sides);
        placedSides(model, sides);
    }
    const auto placed = [&](u32 bone) -> const Placed& {
        if (!bone) return model;
        if (bone != partBone) {
            simd::Mtx b;
            simd::load(b, at(bones + 48 * (bone - 1)));
            simd::done();
            simd::multiply(part.place, model.place, b);
            placedSides(part, sides);
            partBone = bone;
        }
        return part;
    };
    const float offset = getf(body + 0x154), farther = 1.f / (gfx::detail() * gfx::detail());  // (to what chooses the meshes)
    u32 lateItems = 0, numLate = 0;
    bool faded = false, queued = false;
    for (; batch; batch = get32(batch)) {
        bool first = true;
        for (u32 piece = get32(batch + 4); piece; piece = get32(piece)) {
            u32 count = 0;
            if (flags & kFlat) {
                for (u32 ref = get32(piece + 8); ref && count < kItems; ref = get32(ref)) s_items[count++] = {ref, alpha};
                faded = false;
            } else {
                Late& late = s_late[numLate];
                late = {batch, piece, s_lateItems + lateItems, 0};
                for (u32 ref = get32(piece + 8); ref; ref = get32(ref)) {
                    const u32 mesh = get32(ref + 4), rangeNumber = get16(mesh + 2);
                    u32 a = alpha;
                    if (rangeNumber != 0xFFFF) {
                        const u32 range = get32(geometry + 0x1C) + 0x14 * rangeNumber;
                        float square;
                        if (flags & kFarthest) {
                            square = 1e15f;
                        } else if (flags & kNearest) {
                            square = 0.f;
                        } else if (flags & kFixedDetail) {
                            square = std::min(offset * offset, 1e37f);
                        } else {
                            const simd::Mtx& m = placed(get16(range + 2)).place;
                            const float x = moved(m, range + 4, 0), y = moved(m, range + 4, 1), z = moved(m, range + 4, 2);
                            square = std::clamp(offset * std::fabs(offset) + farther * (x * x + y * y + z * z), 0.f, 1e37f);
                        }
                        const u32 nearest = get8(mesh + 7), farthest = get8(mesh + 8), distances = get32(range + 0x10);
                        const float from = nearest ? getf(distances + 4 * (nearest - 1)) : 0.f, to = farthest != 0xFF ? getf(distances + 4 * (farthest - 1)) : 1e15f;
                        const float fadeFrom = 0.92f * from, fadeTo = 1.08f * to;
                        if (square < fadeFrom * fadeFrom || square > fadeTo * fadeTo) continue;
                        if (!(flags & kAllMeshes) && !sees(placed(get16(ref + 10)), sides, get32(mesh + 0x20))) continue;
                        const float distance = simd::root(square);
                        if (distance < from || distance > to) {
                            if (!clear && solid && !(flags & kNow) && pass == 0) {
                                if (!queued) queue(false, flags | kOnlyFading);
                                queued = true;
                                continue;
                            }
                            const float part = distance < from ? (distance - fadeFrom) / (from - fadeFrom) : (fadeTo - distance) / (fadeTo - to);
                            faded = true;
                            a = u32(float(alpha) * std::clamp(part, 0.f, 1.f));
                        } else if (flags & kOnlyFading) {
                            continue;
                        }
                    } else {
                        if (flags & kOnlyFading) continue;
                        if (!(flags & kAllMeshes) && !sees(placed(get16(ref + 10)), sides, get32(mesh + 0x20))) continue;
                    }
                    if (a != 255) {
                        if (lateItems < 512) s_lateItems[lateItems++] = {ref, a}, late.count++;
                    } else if (count < kItems) {
                        s_items[count++] = {ref, 255};
                    }
                }
                if (late.count && numLate < 128) numLate++;
            }
            if (!count) continue;
            if (first) formats(c, batch);
            first = false;
            look.material = materials + 0x110 * get16(piece + 4);
            meshesDraw(c, s_items, count, look);
        }
    }
    if (!numLate) return;
    const u32 state = get32(0x80096200);
    if (faded && alpha == 255) call(c, 0x7FD34414, state, 1), call(c, 0x7FD33D10, state, 1);
    batch = 0;
    for (u32 i = 0; i < numLate; i++) {
        const Late& late = s_late[i];
        if (batch != late.batch) formats(c, batch = late.batch);
        look.material = materials + 0x110 * get16(late.piece + 4);
        meshesDraw(c, late.items, late.count, look);
    }
    if (faded && alpha == 255) call(c, 0x7FD34414, state, 0), call(c, 0x7FD33D10, state, 3);
}

// ModelDetailBits (depth, radius): what of a material is too far to see
void hle_ModelDetailBits(Ctx& c) {
    putArg(c, 1, c.f[1] / double(gfx::detail()));
    ORIG(ModelDetailBits)(c);
}

// fn_7FD276CC (model, place, second, flags, detail): decomp/src/Engine/StaticModel.cpp
void hle_StaticModelBodyDraw(Ctx& c) {
    enum : u32 { kNoLights = 2, kNoMaterial = 8, kNow = 0x80 };
    const u32 model = c.r[3], placeAt = c.r[4], flags = c.r[6], detail = c.r[7], alpha = get8(model + 0x0F);
    const bool second = c.r[5] & 0xFF;
    if (!get32(model + 8)) return;
    const u32 geometry = get32(get32(model + 8));
    if (!get16(geometry + 0x26)) return;
    const u32 solid = get32(geometry + 4), seeThrough = get32(geometry + 8);
    if (!(flags & kNow)) {  // what is see-through waits
        const auto queue = [&](bool which) { call(c, 0x7FD2458C, model, placeAt, which, flags, detail); };
        if (second) return queue(true);
        if (alpha < 0xFF) {
            if (solid) queue(false);
            if (seeThrough) queue(true);
            return;
        }
        if (seeThrough) queue(true);
    }
    u32 batch = second ? seeThrough : solid;
    if (!batch) return;
    const Frame frame(c);
    alignas(16) simd::Mtx place, turn;
    simd::load(place, at(placeAt));
    simd::done();
    const float unit = simd::rootEstimate(place.m[0][0] * place.m[0][0] + place.m[1][0] * place.m[1][0] + place.m[2][0] * place.m[2][0]);
    float normals[9];
    for (u32 i = 0; i < 3; i++) {
        for (u32 k = 0; k < 3; k++) turn.m[i][k] = place.m[i][k], normals[3 * i + k] = place.m[i][k] * unit;
        turn.m[i][3] = 0.f;
    }
    if (get32(get32(c.r[13] - 21056) + 0x80) & 0x3F) call(c, 0x8003785C, 0);  // which matrix
    gxFlushGatherPipe();
    if (gxDirect()) {
        gfx::meshRows(0, place.m[0], 12), gfx::meshRows(120, turn.m[0], 12), gfx::meshNormals(0, normals, 1.f);
    } else {
        sendRows(0, place.m[0]), sendRows(120, turn.m[0]), sendNormals(normals, 0, 1.f);
    }
    if (!(flags & kNoMaterial)) {
        call(c, 0x7FD34A78);
        if (!(flags & kNoLights)) {
            const u32 sphere = get32(geometry + 0x10), center = frame.room();
            const float x = getf(sphere), y = getf(sphere + 4), z = getf(sphere + 8);
            for (int i = 0; i < 3; i++) putf(center + 4 * i, place.m[i][0] * x + place.m[i][1] * y + place.m[i][2] * z + place.m[i][3]);
            putArg(c, 1, getf(sphere + 12));
            call(c, 0x7FD2F26C, center);
        }
    }
    const u32 color = frame.room() + 16, materials = get32(model) + 8;
    put32(color, get32(model + 0x0C));
    Look look{color, 0, flags, 0, detail, 0., false, 0, normals};
    for (; batch; batch = get32(batch)) {
        formats(c, batch);
        for (u32 piece = get32(batch + 4); piece; piece = get32(piece)) {
            u32 count = 0;
            for (u32 ref = get32(piece + 8); ref && count < kItems; ref = get32(ref)) s_items[count++] = {ref, alpha};
            look.material = materials + 0x110 * get16(piece + 4);
            meshesDraw(c, s_items, count, look);
        }
    }
}

// That for many places of one model, with kNow and no detail left out (flags 0x20080 of StaticModelDraw), both of its parts
void staticModelsDraw(Ctx& c, u32 model, const StaticPlace* const* places, u32 count) {
    constexpr u32 kColorsNow = 0x7FE05E50;  // gTevColors: what the game believes the chip has
    if (!count || !get32(model + 8)) return;
    const u32 geometry = get32(get32(model + 8)), gx = get32(c.r[13] - 21056);
    if (!get16(geometry + 0x26)) return;
    const Frame frame(c);
    call(c, 0x7FD34A78);
    {
        const u32 sphere = get32(geometry + 0x10), center = frame.room();
        const simd::Mtx& place = places[0]->place;
        const float x = getf(sphere), y = getf(sphere + 4), z = getf(sphere + 8);
        for (int i = 0; i < 3; i++) putf(center + 4 * i, place.m[i][0] * x + place.m[i][1] * y + place.m[i][2] * z + place.m[i][3]);
        putArg(c, 1, getf(sphere + 12));
        call(c, 0x7FD2F26C, center);
    }
    const u32 color = frame.room() + 16, materials = get32(model) + 8;
    u32 last = 0;
    for (const u32 part : {4u, 8u})  // solid, see-through
        for (u32 batch = get32(geometry + part); batch; batch = get32(batch)) {
            formats(c, batch);
            for (u32 piece = get32(batch + 4); piece; piece = get32(piece))
                for (u32 ref = get32(piece + 8); ref; ref = get32(ref)) {
                    const u32 mesh = get32(ref + 4), f = get16(mesh + 4), list = get32(mesh + 0x24), size = get32(mesh + 0x28);
                    descriptors(c, f);
                    put32(color, last = places[0]->color);
                    putArg(c, 1, 0.);
                    call(c, 0x7FD34F94, materials + 0x110 * get16(piece + 4), color, f & kColors ? 1 : 0, 0, 0, 0);
                    const float scale = float(c.f[1]);
                    if (get32(gx + 0x80) & 0x3F) call(c, 0x8003785C, 0);  // which matrix
                    const bool direct = settle(gx, c);
                    gfx::MeshArrays arrays{};
                    arraysOf(arrays, mesh);
                    direct ? gfx::meshArrays(arrays) : sendArrays(arrays);
                    for (u32 i = 0; i < count; i++) {
                        const StaticPlace& p = *places[i];
                        if (i + 1 < count) simd::ahead(places[i + 1]), simd::ahead(&places[i + 1]->color);
                        if (p.color != last) {
                            last = p.color;
                            if (direct) {
                                gfx::konst(0, last);
                            } else {
                                gp8(0x61), gp32(0xE0800000 | (last & 255) << 12 | last >> 24);
                                gp8(0x61), gp32(0xE1800000 | (last >> 16 & 255) << 12 | (last >> 8 & 255));
                            }
                        }
                        const auto& m = p.place.m;
                        const float unit = scale * simd::rootEstimate(m[0][0] * m[0][0] + m[1][0] * m[1][0] + m[2][0] * m[2][0]);
                        alignas(16) const float turn[12] = {m[0][0], m[0][1], m[0][2], 0.f, m[1][0], m[1][1], m[1][2], 0.f, m[2][0], m[2][1], m[2][2], 0.f};
                        const float normals[9] = {m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2], m[2][0], m[2][1], m[2][2]};
                        if (direct) {
                            gfx::meshRows(0, m[0], 12), gfx::meshRows(120, turn, 12), gfx::meshNormals(0, normals, unit);
                            gfx::meshList(list, size);
                        } else {
                            sendRows(0, m[0]), sendRows(120, turn), sendNormals(normals, 0, unit);
                            gp8(0x40), gp32(list), gp32(size);
                        }
                    }
                    put32(kColorsNow, last);
                }
        }
}

// TilesDraw, TilesDrawFading (detail): decomp/src/Engine/TileQueue.cpp. The ground of the Death Stars, some seven
// hundred tiles a frame, by material; from one to the next mostly only the place differs.
static void tilesDraw(Ctx& c, u32 lists, bool fading) {
    const Frame frame(c);
    const double detail = c.f[1];
    const u32 renderer = 0x80096200, count = get32(0x80095DB8), places = get32(0x80095DA0), spheres = get32(0x80095DA4), materials = get32(0x80095DB4);
    const u32 gx = get32(c.r[13] - 21056);
    call(c, 0x7FD34A78);
    putArg(c, 1, detail);
    call(c, 0x7FD341D0, get32(renderer));
    const u32 color = frame.room();
    u32 vertexFlags = 0xFFFF;
    bool lit = true;
    gfx::MeshArrays arrays{};
    for (u32 i = 0; i < count; i++) {
        const u32 first = get32(lists + 4 * i), part = materials + 12 * i;  // TilePart
        if (!first) continue;
        bool set = false, settled = false, direct = false;  // the game has set up the material; nothing waits; the chip takes what comes
        float by = 1.f, sentBy = 0.f, setBy = 1.f;
        u32 setWanted = 0;
        u32 writesDepth = 0, test = ~0u, alpha0 = ~0u, alpha1 = ~0u;  // what the game has set up with it
        u32 wantTest = ~0u, want0 = ~0u, want1 = ~0u;
        put32(color, fading ? 0xFFFFFF00 : 0xFFFFFFFF);
        const Look look{color, get32(get32(part)) + 8 + 0x110 * get16(get32(part + 8) + 4), 0, 0, 0, 0., false, 0, nullptr};
        for (u32 pass = 0; pass < (fading ? 1u : 2u); pass++)  // (those that lamps shine on last, where the order does not matter)
        for (u32 piece = first; piece; piece = get32(piece + 0x14)) {
            const u32 number = get16(piece), sphere = spheres + 16 * number;
            if (const u32 next = get32(piece + 0x14)) {  // (they lie in any order)
                const u32 n = get16(next);
                simd::ahead(at(places + 48 * n)), simd::ahead(at(places + 48 * n + 32)), simd::ahead(at(spheres + 16 * n));
            }
            const float radius = getf(sphere + 12);
            if (!fading && (radius > 0.f) != bool(pass)) continue;
            if (radius > 0.f) {
                putArg(c, 1, radius);
                call(c, 0x7FD2F26C, sphere);
                lit = true, settled = false;
            } else if (lit) {
                call(c, 0x7FD2F168);
                lit = false, settled = false;
            }
            const u32 t = fading ? get32(piece + 4) : 3, a0 = fading ? get8(piece + 2) : 255, a1 = get8(piece + 3);
            if (((t ^ wantTest) | (a0 ^ want0) | (a1 ^ want1)) != 0) wantTest = t, want0 = a0, want1 = a1, settled = false;
            alignas(16) simd::Mtx place, turn;
            simd::load(place, at(places + 48 * number));
            simd::done();
            const float unit = simd::rootEstimate(place.m[0][0] * place.m[0][0] + place.m[1][0] * place.m[1][0] + place.m[2][0] * place.m[2][0]);
            float normals[9];
            for (u32 r = 0; r < 3; r++) {
                for (u32 k = 0; k < 3; k++) turn.m[r][k] = normals[3 * r + k] = place.m[r][k];
                turn.m[r][3] = 0.f;
            }
            bool placed = false;
            for (u32 ref = get32(get32(piece + 0x10) + 8); ref; ref = get32(ref)) {
                const u32 mesh = get32(ref + 4), f = get16(mesh + 4), list = get32(mesh + 0x24), size = get32(mesh + 0x28);
                u64 kept = 0;
                u32 wanted = 0;
                if (f != vertexFlags || !settled) {
                    gfx::lookEnd();
                    descriptors(c, vertexFlags = f);
                    formats(c, get32(part + 4));
                    direct = settle(gx, c);
                    if (direct) kept = lookKey(look, 0, false, f | t << 16 | 1u << 24, get8(list) & 7);
                    const u32 wants = get32(0x80096208) + 4;  // RenderState::mWanted
                    if (kept && gfx::lookStart(kept, by, wanted, 0xFFFFFF00 | a0, shineOf(c, look.material), 0, a1)) {
                        if (wanted) wr16(wants, u16(get16(wants) | wanted));
                        kept = 0, by = scaleOf(look.material);
                    } else {
                        if (!set) {
                            set = true;
                            const u32 before = get16(wants);
                            wr16(wants, 0);
                            call(c, 0x7FD27B00, part, fading);
                            wanted = get16(wants);
                            wr16(wants, u16(before | wanted));
                            setBy = getf(0x80096108), setWanted = wanted;
                            writesDepth = get8(get32(0x80096208) + 0x4C);
                            test = alpha0 = alpha1 = ~0u;
                        }
                        by = setBy, wanted = setWanted;
                        if (t != test) call(c, 0x7FD34F20, test = t, writesDepth);
                        if (a0 != alpha0) call(c, 0x7FD2CA50, 0, alpha0 = a0);
                        if (a1 != alpha1) call(c, 0x7FD2CA50, 1, alpha1 = a1);
                        call(c, 0x80037BB4, 0);
                        direct = settle(gx, c);
                    }
                    settled = true;
                }
                arraysOf(arrays, mesh);
                direct ? gfx::meshArrays(arrays) : sendArrays(arrays);
                if (kept && direct) gfx::lookMake(kept, by, wanted, 0xFFFFFF00 | a0, list, a1);
                if (!placed || by != sentBy) {
                    placed = true, sentBy = by;
                    const float scale = unit * (by != 0.f ? by : 1.f);
                    if (direct) gfx::meshRows(0, place.m[0], 12), gfx::meshRows(120, turn.m[0], 12), gfx::meshNormals(0, normals, scale);
                    else sendRows(0, place.m[0]), sendRows(120, turn.m[0]), sendNormals(normals, 0, scale);
                }
                if (direct) gfx::meshList(list, size);
                else gp8(0x40), gp32(list), gp32(size);
            }
        }
        gfx::lookEnd();
    }
    put32(0x8009610C, vertexFlags);
    putArg(c, 1, 1.);
    call(c, 0x7FD341D0, get32(renderer));
}
void hle_TilesDraw(Ctx& c) { tilesDraw(c, get32(0x80095DA8), false); }
void hle_TilesDrawFading(Ctx& c) { tilesDraw(c, get32(0x80095DB0), true); }

// GXSendTexSizes: the sizes of textures for the GameCube's coordinates in texels; the renderer here does not ask
void hle_GXSendTexSizes(Ctx&) {}

}  // namespace rt
