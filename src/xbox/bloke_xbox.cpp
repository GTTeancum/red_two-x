// Soldiers and what moves like them (decomp/src/Game/ObjBloke.cpp): hundreds of them stand around in places, and
// from some distance each is a picture or two that faces the camera.
#include <algorithm>
#include <cmath>

#include "gen.h"
#include "guest_xbox.h"
#include "simd_xbox.h"

namespace rt {
namespace {
constexpr u32 kCamera = 0x80095D80, kMission = 0x7FDE822C, kParty = 22, kUp = 0x7FDE81E0;
constexpr u32 kPictures = 0x800960E8, kNumPictures = 0x800960EC, kMostPictures = 0x800960E4;
constexpr u32 kTexObjs = 0x7FDF8510, kNormal = 0x7FDF8760, kLists = 0x7FDF876C, kCounts = 0x7FDF87B4, kShadows = 0x7FDF87D8;
enum { kWomprat = 7, kDancer = 8 };

s32 whole(float x) { return s32(x); }

// A picture seen from the camera, for BlokePicturesDraw: not farther away than about 5000
void addPicture(u32 bloke, u32 texture, u8 column, u8 frame, bool shadow, u8 look, u32 width) {
    const u32 n = u32(rd16(kNumPictures));
    if (n >= rd16(kMostPictures)) return;
    const u32 camera = get32(kCamera);
    float way[3], square = 0.f, ahead = 0.f;
    for (u32 i = 0; i < 3; i++) {
        way[i] = getf(bloke + 0xA8 + 4 * i) - getf(camera + 0x24 + 4 * i);
        square += way[i] * way[i], ahead += way[i] * getf(camera + 0x18 + 4 * i);
    }
    if (!(square < 25000000.f && ahead >= 0.f)) return;
    const u32 count = rd16(kCounts + 2 * texture);
    wr16(kCounts + 2 * texture, u16(count + 1));
    wr16(get32(kLists + 4 * texture) + 2 * count, u16(n));
    wr16(kNumPictures, u16(n + 1));
    const u32 to = get32(kPictures) + 0x20 * n;
    for (u32 i = 0; i < 12; i += 4) put32(to + i, get32(bloke + 0xA8 + i)), put32(to + 12 + i, get32(bloke + 0x9C + i));
    put32(to + 24, width);
    shadow = shadow && square < 1000000.f;
    put32(to + 28, u32(column) << 24 | u32(frame) << 16 | 0xFF00 | look | (shadow ? 0x80 : 0));
    if (shadow) wr16(kShadows + 2 * texture, u16(rd16(kShadows + 2 * texture) + 1));
}

// --- drawing the pictures: the game's function sets everything up, and has nothing to draw itself
bool s_pictures = false;
u32 s_texture = 0, s_count = 0;

// Vertices by way of the gather pipe, in commands that fit into it whole
class Quads {
public:
    explicit Quads(u32 bytes) : m_bytes(bytes) {}  // of one picture, of m_vertices
    u8* next(u32 vertices) {
        if (!m_at || m_at + m_bytes > g_pipeEnd) {
            flush();
            m_start = g_pipe, m_at = m_start + 3;
        }
        m_vertices += vertices;
        u8* const at = m_at;
        m_at += m_bytes;
        return at;
    }
    void flush() {
        if (m_at) {
            m_start[0] = 0x80, m_start[1] = u8(m_vertices >> 8), m_start[2] = u8(m_vertices);
            while ((m_at - g_pipeBuf) & 31) *m_at++ = 0;
            g_pipe = m_at, m_at = nullptr, m_vertices = 0;
            pipeFull();
        } else {  // what was in it: whole bursts, so that all of it goes
            while ((g_pipe - g_pipeBuf) & 31) gp8(0);
            if (g_pipe != g_pipeBuf) pipeFull();
        }
    }

private:
    u32 m_bytes, m_vertices = 0;
    u8 *m_at = nullptr, *m_start = nullptr;
};
inline void place(u8* to, float x, float y, float z) {
    u32* const w = reinterpret_cast<u32*>(to);
    w[0] = __builtin_bswap32(fbits(x)), w[1] = __builtin_bswap32(fbits(y)), w[2] = __builtin_bswap32(fbits(z));
}
inline u8 coord(float x) { return u8(std::clamp(whole(128.f * x), 0, 255)); }

struct Shape {
    float x, height, z;   // half of its width along the camera's x axis
    u8 s0, s1, t0, t1, neck;
};
struct View {
    u32 camera;
    float rightX, rightZ, turn[2][3];
    View() : camera(get32(kCamera)), rightX(getf(0x7FDF8098)), rightZ(getf(0x7FDF809C)) {
        for (u32 i = 0; i < 3; i++) turn[0][i] = getf(camera + 0x74 + 4 * i), turn[1][i] = getf(camera + 0x94 + 4 * i);
    }
    Shape shape(u32 picture) const {
        Shape p;
        const u32 what = get32(picture + 28), look = what & 0x7F;
        const float size = look == kDancer ? .6f : look == kWomprat ? 1.7f : 1.f;
        p.x = rightX * (size * 1.11f), p.z = rightZ * (size * 1.11f), p.height = size * 2.96f;
        float to[2];  // where it looks, along the camera's x and z axes: one of eight rows
        for (int k = 0; k < 2; k++) to[k] = turn[k][0] * getf(picture + 12) + turn[k][1] * getf(picture + 16) + turn[k][2] * getf(picture + 20);
        const float x = std::fabs(to[0]), z = std::fabs(to[1]);
        s32 row = x >= z ? 1 + (x - 2.f * z >= 0.f) : 0 + (2.f * x - z >= 0.f);
        if (to[1] < 0.f) row = 4 - row;
        if (to[0] < 0.f) row = 8 - row;
        row &= 7;
        const float width = getf(picture + 24), s = width * float(s32((what >> 24) + (what >> 16 & 0xFF)));
        p.s0 = coord(s), p.s1 = coord(s + width);
        p.t0 = u8(16 * row), p.t1 = u8(16 * row + 16), p.neck = coord(.0375f + .125f * float(row));
        return p;
    }
};
u32 pictureAt(u32 i) { return get32(kPictures) + 0x20 * rd16(get32(kLists + 4 * s_texture) + 2 * i); }

void drawShadows(const View& view) {
    constexpr u32 kVertex = 14;
    Quads quads(4 * kVertex);
    const u32 light = get32(0x800961A0);
    const float sun[3] = {getf(light + 0x10), getf(light + 0x14), getf(light + 0x18)};
    const float rise = std::fabs(sun[1]) > .0001f ? sun[1] : .0001f;
    for (u32 i = 0; i < s_count; i++) {
        const u32 picture = pictureAt(i);
        if (!(get8(picture + 31) & 0x80)) continue;
        const Shape p = view.shape(picture);
        const float x = getf(picture), y = getf(picture + 4), z = getf(picture + 8), far = -p.height / rise;
        // (far: where the sun throws the shadow of his head)
        const float tip[3] = {x + sun[0] * far, y + p.height + sun[1] * far, z + sun[2] * far};
        const float along[3] = {tip[0] - x, tip[1] - y, tip[2] - z};
        const float square = along[0] * along[0] + along[1] * along[1] + along[2] * along[2];
        const float one = square > 0.f ? 1.f / simd::root(square) : 0.f;
        const float sideX = -along[2] * one, sideZ = along[0] * one, high = tip[1] + .15f;  // (across it and the axis upward)
        u8* v = quads.next(4);
        const auto put = [&](float px, float pz, u8 s, u8 t) { place(v, px, high, pz), v[12] = s, v[13] = t, v += kVertex; };
        put(x - sideX, z - sideZ, p.s0, p.t1);
        put(tip[0] - sideX, tip[2] - sideZ, p.s0, p.t0);
        put(tip[0] + sideX, tip[2] + sideZ, p.s1, p.t0);
        put(x + sideX, z + sideZ, p.s1, p.t1);
    }
    quads.flush();
}

void drawPictures(const View& view) {
    constexpr u32 kVertex = 19;
    const bool party = get32(kMission) == kParty;
    Quads quads((party ? 8 : 4) * kVertex);
    u8 normal[3];
    for (u32 i = 0; i < 3; i++) normal[i] = u8(s8(std::clamp(whole(64.f * getf(kNormal + 4 * i)), -128, 127)));
    const float clear = getf(0x800951F0);
    float eye[3], right[3], up[3];
    for (u32 i = 0; i < 3; i++) eye[i] = getf(view.camera + 0x24 + 4 * i), right[i] = 1.1f * getf(view.camera + 4 * i), up[i] = .6f * getf(view.camera + 12 + 4 * i);
    up[1] = 0.f;
    for (u32 i = 0; i < s_count; i++) {
        const u32 picture = pictureAt(i);
        const Shape p = view.shape(picture);
        const float x = getf(picture), y = getf(picture + 4), z = getf(picture + 8);
        u32 alpha = get8(picture + 30);
        if (party) alpha = u8(whole(float(alpha) * clear));
        u8* v = quads.next(party ? 8 : 4);
        const auto put = [&](float px, float py, float pz, u8 s, u8 t) {
            place(v, px, py, pz);
            *reinterpret_cast<u32*>(v + 12) = normal[0] | normal[1] << 8 | normal[2] << 16 | (alpha << 3 >> 8) << 24;
            v[16] = u8(alpha << 3), v[17] = s, v[18] = t;
            v += kVertex;
        };
        // (the dancers': the lower part turns about the upright axis only, the upper part, his head, faces the
        // camera and gets larger with the distance)
        const float top = y + (party ? .7f * p.height : p.height);
        const u8 t = party ? p.neck : p.t0;
        put(x - p.x, y, z - p.z, p.s0, p.t1);
        put(x - p.x, top, z - p.z, p.s0, t);
        put(x + p.x, top, z + p.z, p.s1, t);
        put(x + p.x, y, z + p.z, p.s1, p.t1);
        if (!party) continue;
        const float way[3] = {eye[0] - x, eye[1] - y, eye[2] - z};
        const float away = simd::root(way[0] * way[0] + way[1] * way[1] + way[2] * way[2]);
        const float size = 1.f + std::clamp(.009000001f * (away - 200.f), 0.f, 3.f);
        const float rx = size * right[0], ry = size * right[1], rz = size * right[2], ux = size * up[0], uz = size * up[2];
        put(x - rx - ux, top - ry, z - rz - uz, p.s0, p.neck);
        put(x - rx + ux, top - ry, z - rz + uz, p.s0, p.t0);
        put(x + rx + ux, top + ry, z + rz + uz, p.s1, p.t0);
        put(x + rx - ux, top + ry, z + rz - uz, p.s1, p.neck);
    }
    quads.flush();
}
}  // namespace

void hle_BlokePicturesDraw(Ctx& c) {
    s_pictures = true;
    ORIG(BlokePicturesDraw)(c);
    s_pictures = false;
}
// The pictures of one texture come next: the game's loops over them end at once
void hle_GXLoadTexObj(Ctx& c) {
    if (s_pictures && (s_texture = (c.r[3] - kTexObjs) / 0x20) < 18) {
        s_count = rd16(kCounts + 2 * s_texture);
        wr16(kCounts + 2 * s_texture, 0);
    }
    ORIG(GXLoadTexObj)(c);
}
void hle_GXBegin(Ctx& c) {
    const bool shadows = c.r[5] != 0;
    if (!s_pictures) return ORIG(GXBegin)(c);
    c.r[5] = 0;
    ORIG(GXBegin)(c);
    const View view;
    shadows ? drawShadows(view) : drawPictures(view);
}

// ObjBlokeDraw (soldier, pass): most have no model, only a picture in pass 4, and nothing in the others
void hle_ObjBlokeDraw(Ctx& c) {
    const u32 bloke = c.r[3], pass = c.r[4];
    if (pass != 4 && pass > 1) return;
    if (get32(bloke + 0xC8)) return ORIG(ObjBlokeDraw)(c);
    const u32 look = get8(bloke + 0x1E8);
    if (pass == 1) {
        if (!(getf(bloke + 0xCC) < (look == kDancer ? 80.f : look == kWomprat ? 400.f : 120.f))) g_base[bloke + 0xDC] = 0;
    } else if (pass == 4) {
        const u32 anim = 0x8005DB78 + 8 * get8(bloke + 0x1F8);
        if (!get8(anim + 6)) put32(bloke + 0x200, 0);
        addPicture(bloke, get8(anim + 4) + 2 * look, get8(anim + 5), u8(whole(getf(bloke + 0x200))), look != kDancer, u8(look), get32(anim));
    }
}

// ObjBlokeUpdateAsleep (soldier): sets him down on the ground below. The scene puts nearly all of them where they
// were the frame before: then that is where they stand again. (Each has the ground looked up anew now and then.)
void hle_ObjBlokeUpdateAsleep(Ctx& c) {
    struct Stand {
        u32 bloke, pos[3], turned, up, y, until;
    };
    static Stand s_stands[1024];
    static u32 s_calls = 0;
    const u32 bloke = c.r[3], at = bloke + 0x84, number = get32(bloke + 12) & 1023;
    Stand& s = s_stands[number];
    u32 turned = 0, up = 0;
    for (u32 i = 0; i < 36; i += 4) turned = (__builtin_rotateleft32(turned, 5) ^ rd32(at + i)) * 0x9E3779B1u;
    for (u32 i = 0; i < 12; i += 4) up = (__builtin_rotateleft32(up, 5) ^ rd32(kUp + i)) * 0x9E3779B1u;
    const u32 x = rd32(at + 36), y = rd32(at + 40), z = rd32(at + 44);
    s_calls++;
    if (s.bloke != bloke || s.pos[0] != x || s.pos[1] != y || s.pos[2] != z || s.turned != turned || s.up != up || s32(s.until - s_calls) < 0) {
        ORIG(ObjBlokeUpdateAsleep)(c);
        u32 after = 0;
        for (u32 i = 0; i < 36; i += 4) after = (__builtin_rotateleft32(after, 5) ^ rd32(at + i)) * 0x9E3779B1u;
        const bool same = after == turned && rd32(at + 36) == x && rd32(at + 44) == z;  // (the turn to stand upright changed nothing)
        s = {same ? bloke : 0, {x, y, z}, turned, up, rd32(at + 40), s_calls + 40000 + 41 * number};
        return;
    }
    put32(at + 0x34, 0);
    const float a = getf(at + 0x30), b = getf(at + 0x38);
    putf(at + 0x3C, simd::root(a * a + b * b));
    put32(at + 40, s.y);
    call(c, get32(get32(bloke + 0x80) + 12), bloke);
    call(c, 0x7FCA7684, bloke, get32(bloke + 0xF4));
}
}  // namespace rt
