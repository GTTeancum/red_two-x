// GX textures on the NV2A (see nv2a_tex.h).
//
// The GameCube stores textures big-endian in small tiles; the NV2A wants power-of-two textures
// swizzled (Morton order) or DXT blocks, little-endian. Each texture is converted once, square
// by square through a buffer that fits the L1 cache, into one pool of write-combined memory, and
// stays there until the pool needs the room (least recently used first, once the GPU is done
// with it) or the game changed the texels. Formats keep their size where the NV2A has the same
// one.
//
// Most of what the game draws with is CMPR and I4 textures of 512x512 with mipmaps, more than
// there is memory for a second copy of. Those are converted where they are: CMPR is DXT1 in
// another order, and an I4 texture becomes a grey DXT1 one, which has the same size too (the
// combiners read an intensity texture's alpha from its blue, nv2a_rc.cpp). I8 ones with mipmaps are
// swizzled in place (Ison Corridor's nebula is one of 1.4 MB). The GPU wants
// textures at multiples of 128 bytes and the GameCube's are at multiples of 32, so the texture
// moves up by as much as 96 bytes, over its own last mipmap levels, which are dropped.
#include "nv2a_tex.h"

#include <xboxkrnl/xboxkrnl.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "buttons_xbox.h"
#include "nv2a_kit.h"
#include "../runtime/runtime.h"

extern "C" {
#include <pbkit/nv_regs.h>
}

namespace rt {
extern u32 g_mem1Phys;
}

namespace rt::nv {
extern u32 g_texHoleGen;
extern void (*g_texBeforeWait)();
namespace {

constexpr u32 kGranule = 512;
u8* s_pool = nullptr;
u32 s_granules = 0;
// More of it, lent by the display lists while they do not need it (texLend): the granules after s_more, which is never given
u8* s_pool2 = nullptr;
u32 s_pool2Phys = 0, s_more = ~0u;
std::vector<u32> s_bits;  // a bit a granule: taken
u32 s_next = 0;           // where the last search ended
u32 s_usedGranules = 0;

enum Kind : u8 { kFree, kTexture, kPalette, kCopy, kInPlace };  // kInPlace: in the game's memory, nothing in the pool
struct Entry {
    Tex tex;
    u64 key = 0;
    u32 addr = 0, bytes = 0;     // in guest memory
    u32 at = 0, count = 0;       // in the pool, granules
    u32 sum = 0;                 // of the texels when converted
    u32 checked = 0;             // frame the texels were last looked at
    u32 lastUse = 0;             // frame
    u32 tick = 0;                // s_tick then
    u32 gens = 0;                // its pages' write counters then (g_memGen)
    u16 looks = 0;               // times it was found unchanged, up to 64
    Kind kind = kFree;
    s16 next = -1;               // hash chain
    u32 gxFormat = 0, gxW = 0, gxH = 0;  // kCopy: what the game thinks is there
    u32 copied = 0;                      // kCopy: the frame of the last one to its start
};
constexpr int kEntries = 1024, kBuckets = 1024;
Entry s_entries[kEntries];
s16 s_buckets[kBuckets];
int s_entryCount = 0;
u32 s_frame = 1;
u32 s_tick = 0;  // counts what is asked for
u32 s_changes = 0;  // of which entries are kCopy
u32 s_fences[4] = {};  // of the last frames, by frame & 3
u32 s_uploads = 0, s_uploadBytes = 0, s_evictions = 0;

Tlut s_tluts[64];
u32 s_tlutNext = 0;

inline u32 bucketOf(u64 key) { return (u32(key ^ (key >> 21) ^ (key >> 43)) * 0x9E3779B1u) >> 22; }

}  // namespace
u32 g_texDrops = 0;
namespace {
void unlink(int i) {
    s16* p = &s_buckets[bucketOf(s_entries[i].key)];
    while (*p >= 0 && *p != i) p = &s_entries[*p].next;
    if (*p == i) *p = s_entries[i].next;
}

void drop(int i) {
    Entry& e = s_entries[i];
    unlink(i);
    g_texDrops++;
    for (u32 g = e.at; g < e.at + e.count; g++) s_bits[g >> 5] &= ~(1u << (g & 31));
    s_usedGranules -= e.count;
    if (e.kind == kCopy) s_changes++;
    e.kind = kFree;
    s_entryCount--;
}

bool idle(const Entry& e) {  // the GPU is done with it
    if (e.lastUse == s_frame) return false;
    if (s_frame - e.lastUse >= 4) return true;
    return r2gpu_passed(s_fences[e.lastUse & 3]);
}

int search(u32 count, u32 from, u32 to) {
    u32 run = 0;
    for (u32 g = from; g < to; g++) {
        if (!(g & 31) && s_bits[g >> 5] == ~0u) {
            run = 0;
            g += 31;
            continue;
        }
        if (s_bits[g >> 5] >> (g & 31) & 1) {
            run = 0;
            continue;
        }
        if (++run == count) return int(g + 1 - count);
    }
    return -1;
}

int freeEntry() {
    static int at = 0;
    for (int n = 0; n < kEntries; n++) {
        at = (at + 1) % kEntries;
        if (s_entries[at].kind == kFree) return at;
    }
    return -1;
}

// makes room by dropping the least recently used entries; false: everything is in use
bool evictOne(bool wait) {
    int best = -1, copy = -1;  // what the game rendered cannot be made again: while it is in use, that goes last of all
    u32 bestAge = 0, copyAge = 0;
    for (int i = 0; i < kEntries; i++) {
        const Entry& e = s_entries[i];
        if (e.kind == kFree || e.kind == kInPlace || e.lastUse == s_frame) continue;
        // the draw being set up may have asked for up to four, and their palettes, already
        const u32 age = s_tick - e.tick;
        if (age < 10) continue;
        if (e.kind == kCopy && s_frame - e.lastUse < 16) {
            if (copy < 0 || age > copyAge) copy = i, copyAge = age;
        } else if (const u32 a = e.kind == kCopy ? age / 64 : age; best < 0 || a > bestAge) best = i, bestAge = a;
    }
    if (best < 0 && (best = copy) >= 0) {
        static u32 logs = 0;
        if (logs++ < 20) logf("tex", "a rendered picture at %08X, %u bytes, has to go", s_entries[best].addr, s_entries[best].count * kGranule);
    }
    if (best < 0) return false;
    if (!idle(s_entries[best])) {
        if (!wait) return false;
        r2gpu_wait(s_fences[s_entries[best].lastUse & 3]);
    }
    drop(best);
    s_evictions++;
    return true;
}

// an entry with room for bytes, linked under key; nullptr if the pool cannot hold it
Entry* allocate(u64 key, u32 bytes, Kind kind) {
    const u32 count = (bytes + kGranule - 1) / kGranule;
    if (!count || count > s_granules) return nullptr;
    int slot;
    while ((slot = freeEntry()) < 0)
        if (!evictOne(true)) return nullptr;
    int at = -1;
    for (;;) {
        if (s_granules - s_usedGranules >= count) {
            at = search(count, s_next, s_granules);
            if (at < 0) at = search(count, 0, std::min(s_granules, s_next + count));
            if (at >= 0) break;
        }
        if (evictOne(true)) continue;
        // everything left is in use by the frame being built: the GPU finishes what it has, then
        // the oldest of this frame's textures go (they are converted again if they come back)
        g_texBeforeWait();
        r2gpu_wait(r2gpu_fence());
        s_frame++;
        s_fences[s_frame - 1 & 3] = r2gpu_fence();
        r2gpu_wait(s_fences[s_frame - 1 & 3]);
        if (!evictOne(true)) return nullptr;
    }
    for (u32 g = at; g < at + count; g++) s_bits[g >> 5] |= 1u << (g & 31);
    s_usedGranules += count;
    s_next = at + count;
    Entry& e = s_entries[slot];
    e = Entry{};
    e.key = key;
    e.at = u32(at);
    e.count = count;
    e.kind = kind;
    if (kind == kCopy) s_changes++;
    e.lastUse = s_frame, e.tick = ++s_tick;
    e.tex.offset = u32(at) > s_more ? s_pool2Phys + (at - s_more - 1) * kGranule : (u32(uintptr_t(s_pool)) & 0x03FFFFFF) + at * kGranule;
    s16& b = s_buckets[bucketOf(key)];
    e.next = b;
    b = s16(slot);
    s_entryCount++;
    return &e;
}
u8* memoryOf(const Entry& e) { return e.at > s_more ? s_pool2 + (e.at - s_more - 1) * kGranule : s_pool + e.at * kGranule; }

Entry* find(u64 key) {
    for (int i = s_buckets[bucketOf(key)]; i >= 0; i = s_entries[i].next)
        if (s_entries[i].key == key) return &s_entries[i];
    return nullptr;
}

// --- texels ------------------------------------------------------------------------------------
inline u16 be16(const u8* p) { return u16((p[0] << 8) | p[1]); }

// A sum over the texels that notices changes: all of a small texture, 128 words spread over a
// larger one (a texture that is rewritten - a movie's frame, a level's texture loaded over
// another - changes everywhere).
u32 sumOf(const u8* p, u32 bytes) {
    const u32* w = reinterpret_cast<const u32*>(p);
    const u32 n = bytes / 4;
    u32 h = n * 0x9E3779B1u;
    const auto mix = [&](u32 v) { h = ((h << 5) | (h >> 27)) * 0x85EBCA77u + v; };
    if (n <= 128) {
        for (u32 i = 0; i < n; i++) mix(w[i]);
    } else {
        const u32 step = n / 64;
        for (u32 i = 0, at = 0; i < 64; i++, at += step) {
            mix(w[at]);
            mix(w[at + step / 2 + (i & 7)]);
        }
    }
    return h;
}

// Whether the texels at addr are not the ones the entry was made from any more, looked at once a
// frame and, as reading them costs cache misses, only when the game has written to their pages
// since (its cache write-backs and DMA show, g_memGen); now and then all the same.
u32 gensOf(u32 addr, u32 bytes) {
    u32 g = 0;
    for (u32 p = (addr & 0x01FFFFFF) >> 12, last = ((addr + bytes - 1) & 0x01FFFFFF) >> 12; p <= last; p++) g += g_memGen[p];
    return g;
}
bool changed(Entry& e, u32 addr, u32 bytes) {
    if (e.checked == s_frame) return false;
    e.checked = s_frame;
    const u32 g = gensOf(addr, bytes);
    if (g == e.gens && (s_frame + addr / 32) % (1 + e.looks)) return false;
    e.gens = g;
    e.looks = u16(std::min(63, e.looks + 1));
    const u8* s = physPtr(addr, bytes);
    return s && sumOf(s, bytes) != e.sum;
}

u32 log2of(u32 v) { return 31 - __builtin_clz(v); }
bool pow2(u32 v) { return !(v & (v - 1)); }

// where texel (x, y) of a w x h texture goes in Morton order
u32 swizzle(u32 x, u32 y, u32 w, u32 h) {
    u32 r = 0, at = 1;
    for (u32 b = 1; b < w || b < h; b <<= 1) {
        if (b < w) r |= (x & b) ? at : 0, at <<= 1;
        if (b < h) r |= (y & b) ? at : 0, at <<= 1;
    }
    return r;
}

struct GxFormat {
    u8 tileW, tileH, tileBytes;
};
constexpr GxFormat kGx[16] = {{8, 8, 32}, {8, 4, 32}, {8, 4, 32}, {4, 4, 32}, {4, 4, 32}, {4, 4, 32}, {4, 4, 64}, {4, 4, 32},
                              {8, 8, 32}, {8, 4, 32}, {4, 4, 32}, {4, 4, 32}, {4, 4, 32}, {4, 4, 32}, {8, 8, 32}, {8, 8, 32}};

u32 levelBytes(u32 fmt, u32 w, u32 h) {
    const GxFormat& f = kGx[fmt];
    return ((w + f.tileW - 1) / f.tileW) * ((h + f.tileH - 1) / f.tileH) * f.tileBytes;
}

enum Conv : u8 { cI4, cI8, cIA4, cIA8, c565, c5A3_X555, c5A3_1555, c5A3_4444, c8888, cC4, cC8, cPal16, cPal32 };

inline u32 rgb5a3(u16 v) {  // -> A8R8G8B8
    if (v & 0x8000) {
        const u32 r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        return 0xFF000000u | ((r << 3 | r >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
    }
    const u32 a = (v >> 12) & 7, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
    return ((a << 5 | a << 2 | a >> 1) << 24) | (r * 17 << 16) | (g * 17 << 8) | b * 17;
}
inline u16 to4444(u16 v) {
    if (v & 0x8000) return u16(0xF000 | ((v >> 3) & 0xF00) | ((v >> 2) & 0xF0) | ((v >> 1) & 0xF));
    const u32 a = (v >> 12) & 7;
    return u16(((a << 1 | a >> 2) << 12) | (v & 0xFFF));
}
inline u16 to1555(u16 v) {
    if (v & 0x8000) return v;
    const u32 a = (v >> 12) & 7, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
    return u16((a >= 4 ? 0x8000 : 0) | ((r << 1 | r >> 3) << 10) | ((g << 1 | g >> 3) << 5) | (b << 1 | b >> 3));
}

const u32* s_pal32 = nullptr;  // the palette for cPal16 / cPal32

// One GX tile's texels, handed to put(x, y, value) in the tile
template <class Put> inline void tile(Conv c, const u8* s, Put put) {
    switch (c) {
    case cI4:
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x += 2, s++) put(x, y, (*s >> 4) * 17), put(x + 1, y, (*s & 15) * 17);
        break;
    case cC4:
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x += 2, s++) put(x, y, *s >> 4), put(x + 1, y, *s & 15);
        break;
    case cI8: case cC8:
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 8; x++) put(x, y, *s++);
        break;
    case cIA4:
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 8; x++, s++) put(x, y, (u32(*s >> 4) * 17 << 8) | (*s & 15) * 17);
        break;
    case cIA8: case c565:  // (IA8: alpha, then intensity)
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++, s += 2) put(x, y, be16(s));
        break;
    case c5A3_X555: case c5A3_1555:
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++, s += 2) put(x, y, to1555(be16(s)));
        break;
    case c5A3_4444:
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++, s += 2) put(x, y, to4444(be16(s)));
        break;
    case c8888:
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++, s += 2)
                put(x, y, (u32(s[0]) << 24) | (u32(s[1]) << 16) | (u32(s[32]) << 8) | s[33]);
        break;
    default: break;
    }
}
// paletted texels expanded (tiles of C4, C8, C14X2)
template <class Put> inline void tilePal(u32 fmt, const u8* s, Put put) {
    if (fmt == 8) {
        tile(cC4, s, [&](int x, int y, u32 v) { put(x, y, s_pal32[v]); });
    } else if (fmt == 9) {
        tile(cC8, s, [&](int x, int y, u32 v) { put(x, y, s_pal32[v]); });
    } else {
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++, s += 2) put(x, y, s_pal32[be16(s) & 0x3FFF]);
    }
}

alignas(16) u8 s_block[32 * 32 * 4];

// a level into swizzled memory
template <class T> void swizzleLevel(Conv c, u32 fmt, const u8* src, u32 w, u32 h, T* dst) {
    const GxFormat& f = kGx[fmt];
    const u32 tilesX = (w + f.tileW - 1) / f.tileW;
    T* out = reinterpret_cast<T*>(s_block);
    const u32 side = std::min({w, h, 32u});
    if (side >= 8) {
        static u16 sx[32], sy[32];
        static u32 made = 0;
        if (made != side) {
            for (u32 i = 0; i < side; i++) sx[i] = u16(swizzle(i, 0, side, side)), sy[i] = u16(swizzle(0, i, side, side));
            made = side;
        }
        for (u32 by = 0; by < h; by += side)
            for (u32 bx = 0; bx < w; bx += side) {
                for (u32 ty = 0; ty < side; ty += f.tileH)
                    for (u32 tx = 0; tx < side; tx += f.tileW) {
                        const u8* s = src + (((by + ty) / f.tileH) * tilesX + (bx + tx) / f.tileW) * f.tileBytes;
                        const u16 *px = sx + tx, *py = sy + ty;
                        if (c == cPal32) tilePal(fmt, s, [&](int x, int y, u32 v) { out[px[x] | py[y]] = T(v); });
                        else tile(c, s, [&](int x, int y, u32 v) { out[px[x] | py[y]] = T(v); });
                    }
                memcpy(dst + swizzle(bx, by, w, h), out, side * side * sizeof(T));
            }
        return;
    }
    // small or thin: texel by texel through the buffer (at most 4 x 1024 texels)
    const u32 texels = w * h;
    std::vector<T> big;
    if (texels * sizeof(T) > sizeof s_block) {
        big.resize(texels);
        out = big.data();
    }
    for (u32 ty = 0; ty * f.tileH < h; ty++)
        for (u32 tx = 0; tx < tilesX; tx++) {
            const u8* s = src + (ty * tilesX + tx) * f.tileBytes;
            const auto put = [&](int x, int y, u32 v) {
                const u32 px = tx * f.tileW + x, py = ty * f.tileH + y;
                if (px < w && py < h) out[swizzle(px, py, w, h)] = T(v);
            };
            if (c == cPal32) tilePal(fmt, s, put);
            else tile(c, s, put);
        }
    memcpy(dst, out, texels * sizeof(T));
}

// a level into linear memory (textures whose sides are not powers of two)
template <class T> void linearLevel(Conv c, u32 fmt, const u8* src, u32 w, u32 h, u8* dst, u32 pitch) {
    const GxFormat& f = kGx[fmt];
    const u32 tilesX = (w + f.tileW - 1) / f.tileW, rowTexels = tilesX * f.tileW;
    static std::vector<T> rows;
    rows.resize(rowTexels * f.tileH);
    for (u32 ty = 0; ty * f.tileH < h; ty++) {
        for (u32 tx = 0; tx < tilesX; tx++, src += f.tileBytes) {
            T* o = rows.data() + tx * f.tileW;
            const auto put = [&](int x, int y, u32 v) { o[y * rowTexels + x] = T(v); };
            if (c == cPal32) tilePal(fmt, src, put);
            else tile(c, src, put);
        }
        for (u32 y = 0; y < f.tileH && ty * f.tileH + y < h; y++)
            memcpy(dst + (ty * f.tileH + y) * pitch, rows.data() + y * rowTexels, w * sizeof(T));
    }
}

inline u32 dxtBits(u32 v) {  // the four rows' 2-bit indices: the left texel in the low bits
    return ((v & 0x03030303u) << 6) | ((v & 0x0C0C0C0Cu) << 2) | ((v >> 2) & 0x0C0C0C0Cu) | ((v >> 6) & 0x03030303u);
}

// CMPR to DXT1: W x H is the texture made (the source's w x h, its last blocks repeated)
void dxtLevel(const u8* src, u32 w, u32 h, u32 W, u32 H, u8* dst) {
    const u32 tilesX = (w + 7) / 8, blocksX = std::max(1u, W / 4), blocksY = std::max(1u, H / 4);
    const u32 srcX = std::max(1u, (w + 3) / 4), srcY = std::max(1u, (h + 3) / 4);
    u32* out = reinterpret_cast<u32*>(dst);
    for (u32 y = 0; y < blocksY; y++) {
        const u32 sy = std::min(y, srcY - 1);
        const u8* row = src + (sy / 2) * tilesX * 32 + (sy & 1) * 16;
        for (u32 x = 0; x < blocksX; x++, out += 2) {
            const u32 sx = std::min(x, srcX - 1);
            const u32* s = reinterpret_cast<const u32*>(row + (sx / 2) * 32 + (sx & 1) * 8);
            const u32 c = s[0];
            out[0] = ((c & 0x00FF00FFu) << 8) | ((c >> 8) & 0x00FF00FFu);
            out[1] = dxtBits(s[1]);
        }
    }
}

// Transparent texels: DXT1 has them black, on the GameCube they have the mean of the block's two
// colors. The combiners put the texture's mean of those in (nv2a_rc.cpp).
struct Holed {
    u32 addr = 0, color = 0;
};
Holed s_holed[64];
u32 s_holedNext = 0, s_holedFilter[32];
u32 holedHash(u32 a) { return (a >> 5 ^ a >> 12 ^ a >> 19) & 1023; }

u32 holeColor(const u8* s, u32 blocks, bool gx) {  // of a level; gx: before the conversion
    u32 r = 0, g = 0, b = 0, n = 0, looked = 0;
    const u32 step = blocks > 4096 ? 3 : 1;
    for (u32 i = 0; i < blocks; i += step) {
        const u8* q = s + 8 * i;
        looked += 16;
        const u32 c0 = gx ? be16(q) : q[0] | q[1] << 8, c1 = gx ? be16(q + 2) : q[2] | q[3] << 8;
        if (c0 > c1) continue;
        const u32 v = *reinterpret_cast<const u32*>(q + 4), h = v & (v >> 1) & 0x55555555u;
        if (!h) continue;
        const u32 k = u32(__builtin_popcount(h));
        n += k;
        r += k * ((c0 >> 11) + (c1 >> 11)), g += k * (((c0 >> 5) & 63) + ((c1 >> 5) & 63)), b += k * ((c0 & 31) + (c1 & 31));
    }
    if (n * 512 < looked) return 0;  // (a texel in 500: not worth a combiner stage)
    r = r * 255 / 62 / n, g = g * 255 / 126 / n, b = b * 255 / 62 / n;
    return r + g + b < 24 ? 0 : (r << 16) | (g << 8) | b;
}

void noteHoles(u32 addr, u32 color) {
    Holed* at = nullptr;
    for (Holed& h : s_holed)
        if (h.addr == addr) at = &h;
    if (at ? (at->color != 0) == (color != 0) : !color) {
        if (at) at->color = color;
        return;
    }
    if (!at) at = &s_holed[s_holedNext++ & 63];
    *at = {addr, color};
    g_texHoleGen++;
    memset(s_holedFilter, 0, sizeof s_holedFilter);
    for (const Holed& h : s_holed)
        if (h.color) s_holedFilter[holedHash(h.addr) >> 5] |= 1u << (holedHash(h.addr) & 31);
}

// RGBA8 to DXT5, a quarter of the size: what the game has in RGBA8 is the glow of suns and clouds
// of 256 x 256 texels, smooth ones with a smooth alpha.
void dxt5Block(const u32* px, u32* out) {
    u32 a0 = 0, a1 = 255;
    for (int i = 0; i < 16; i++) a0 = std::max(a0, px[i] >> 24), a1 = std::min(a1, px[i] >> 24);
    u64 ai = 0;
    if (a0 > a1) {
        const u32 range = a0 - a1;
        for (int i = 0; i < 16; i++) {
            const u32 d = ((a0 - (px[i] >> 24)) * 14 + range) / (2 * range);  // 0..7 from a0 down
            ai |= u64(d == 0 ? 0 : d == 7 ? 1 : d + 1) << (3 * i);
        }
    }
    out[0] = a0 | a1 << 8 | u32(ai) << 16;
    out[1] = u32(ai >> 16);
    // the colors' line: from the mean, along the greatest covariance; what cannot be seen counts little
    s32 mean[3] = {}, total = 0;
    for (int i = 0; i < 16; i++) {
        const s32 w = s32(px[i] >> 27) + 1;
        total += w;
        for (int c = 0; c < 3; c++) mean[c] += w * s32((px[i] >> (8 * c)) & 255);
    }
    float cov[6] = {}, m[3];
    for (int c = 0; c < 3; c++) m[c] = float(mean[c]) / float(total);
    for (int i = 0; i < 16; i++) {
        const float w = float((px[i] >> 27) + 1), d0 = float(px[i] & 255) - m[0], d1 = float((px[i] >> 8) & 255) - m[1], d2 = float((px[i] >> 16) & 255) - m[2];
        cov[0] += w * d0 * d0, cov[1] += w * d0 * d1, cov[2] += w * d0 * d2, cov[3] += w * d1 * d1, cov[4] += w * d1 * d2, cov[5] += w * d2 * d2;
    }
    float v[3] = {1.f, 1.f, 1.f};
    for (int n = 0; n < 4; n++) {
        const float x = v[0] * cov[0] + v[1] * cov[1] + v[2] * cov[2], y = v[0] * cov[1] + v[1] * cov[3] + v[2] * cov[4], z = v[0] * cov[2] + v[1] * cov[4] + v[2] * cov[5];
        const float l = std::max({x < 0 ? -x : x, y < 0 ? -y : y, z < 0 ? -z : z});
        if (l < 1e-3f) break;
        v[0] = x / l, v[1] = y / l, v[2] = z / l;
    }
    const float vv = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    float t[16], lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < 16; i++) {
        t[i] = ((float(px[i] & 255) - m[0]) * v[0] + (float((px[i] >> 8) & 255) - m[1]) * v[1] + (float((px[i] >> 16) & 255) - m[2]) * v[2]) / vv;
        if (px[i] >> 27) lo = std::min(lo, t[i]), hi = std::max(hi, t[i]);
    }
    if (hi < lo) lo = hi = 0.f;
    const auto end = [&](float at) {
        u32 q[3];
        for (int c = 0; c < 3; c++) {
            const float x = std::clamp(m[c] + at * v[c], 0.f, 255.f);
            q[c] = u32(x * (c == 1 ? 63.f : 31.f) / 255.f + 0.5f);
        }
        return q[2] << 11 | q[1] << 5 | q[0];
    };
    out[2] = end(hi) | end(lo) << 16;
    u32 idx = 0;
    if (hi > lo)
        for (int i = 0; i < 16; i++) {
            static const u8 kIndex[4] = {0, 2, 3, 1};
            idx |= u32(kIndex[std::clamp(s32((hi - t[i]) * 3.f / (hi - lo) + 0.5f), 0, 3)]) << (2 * i);
        }
    out[3] = idx;
}
void dxt5Level(const u8* src, u32 w, u32 h, u32* dst) {  // sides of at least 4
    for (u32 t = 0; t < w * h / 16; t++, src += 64, dst += 4) {
        u32 px[16];
        alignas(8) u32 out[4];
        for (int i = 0; i < 16; i++) px[i] = u32(src[2 * i]) << 24 | u32(src[2 * i + 1]) << 16 | u32(src[2 * i + 32]) << 8 | src[2 * i + 33];
        dxt5Block(px, out);
        memcpy(dst, out, 16);
    }
}

// --- palettes -----------------------------------------------------------------------------------
void convertPalette(const u8* s, u32 entries, u32 fmt, u32* out) {
    for (u32 i = 0; i < entries; i++, s += 2) {
        const u16 v = be16(s);
        if (fmt == 0) out[i] = (u32(s[0]) << 24) | s[1] * 0x010101u;  // IA8
        else if (fmt == 1) {
            const u32 r = v >> 11, g = (v >> 5) & 63, b = v & 31;
            out[i] = 0xFF000000u | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
        } else out[i] = rgb5a3(v);
    }
}

const Tlut* tlutOf(u32 reg) {
    const u32 tmem = reg & 0x3FF;
    for (const Tlut& t : s_tluts)
        if (t.tmem == tmem) return &t;
    return nullptr;
}

u32 paletteFor(const Tlut& t, u32 fmt, u32 entries) {  // NV097_SET_TEXTURE_PALETTE's value
    const u64 key = (u64(t.sum) << 32) | (3u << 30) | (fmt << 16) | entries;
    Entry* e = find(key);
    if (!e) {
        const u8* s = physPtr(t.addr, t.entries * 2);
        if (!s) return 0;
        e = allocate(key, entries * 4, kPalette);
        if (!e) return 0;
        u32 pal[256] = {};
        convertPalette(s, std::min(t.entries, entries), fmt, pal);
        memcpy(memoryOf(*e), pal, entries * 4);
    }
    e->lastUse = s_frame, e->tick = ++s_tick;
    const u32 length = entries == 256 ? 0 : 3;  // 256 or 32 entries
    return e->tex.offset | (length << 2);
}

u32 formatReg(u32 color, u32 w, u32 h, u32 levels, bool linear) {
    // context DMA A, no cube map, border from the color register, 2D
    return 1u | (1u << 3) | (2u << 4) | (color << 8) | (levels << 16) |
           (linear ? 0 : (log2of(w) << 20) | (log2of(h) << 24));
}

// --- textures converted in the game's own memory ----------------------------------------------
// Writes past the cache: the GPU does not look into it.
void stream(u8* dst, const void* src, u32 bytes) {  // multiples of 8
    const u8* s = static_cast<const u8*>(src);
    for (u32 i = 0; i < bytes; i += 8)
        __asm__ volatile("movq (%0), %%mm0\n\tmovntq %%mm0, (%1)" : : "r"(s + i), "r"(dst + i) : "mm0", "memory");
    __asm__ volatile("sfence\n\temms" : : : "memory", "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)");
}

// what a converted texture's memory sums up to: the game may move it (to ARAM and back, or to
// another place), and it must not be converted twice
struct Converted {
    u32 sum = 0, dims = 0;  // dims: image0's size and format
    u8 shift = 0, levels = 0;
};
Converted s_converted[1024];
u32 s_convertedNext = 0;
u32 s_inPlace = 0, s_inPlaceBytes = 0;

u8 s_dxtIndex[16][16];  // [max - min][max - v]

inline void greyBlock(const u8* s, u32* out) {  // 4 x 4 texels of an I4 tile: two bytes in each of four rows
    u8 v[16];
    u32 lo = 15, hi = 0;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 2; x++) {
            const u32 b = s[4 * y + x], a = b >> 4, c = b & 15;
            v[4 * y + 2 * x] = u8(a), v[4 * y + 2 * x + 1] = u8(c);
            lo = std::min({lo, a, c}), hi = std::max({hi, a, c});
        }
    const auto grey = [](u32 i) { return ((i << 1 | i >> 3) << 11) | ((i << 2 | i >> 2) << 5) | (i << 1 | i >> 3); };
    out[0] = grey(hi) | (grey(lo) << 16);
    u32 idx = 0;
    if (hi != lo) {
        const u8* t = s_dxtIndex[hi - lo];
        for (int i = 0; i < 16; i++) idx |= u32(t[hi - v[i]]) << (2 * i);
    }
    out[1] = idx;
}

// How far off a grey DXT1 texture is from the I4 texels: the mean over the blocks that vary, in 1/256 of an I4 step
u32 greyError(const u8* src, u32 w, u32 h) {
    u32 err = 0, texels = 0;
    for (u32 t = 0, n = (w / 8) * (h / 8); t < n; t += 5, src += 5 * 32) {
        for (int q = 0; q < 4; q++) {
            const u8* s = src + (q & 1) * 2 + (q >> 1) * 16;
            u32 lo = 15, hi = 0;
            for (int i = 0; i < 8; i++) {
                const u32 b = s[(i >> 1) * 4 + (i & 1)], a = b >> 4, c = b & 15;
                lo = std::min({lo, a, c}), hi = std::max({hi, a, c});
            }
            const int r = int(hi - lo);
            if (!r) continue;
            texels += 16;
            for (int i = 0; i < 8; i++) {
                const u32 b = s[(i >> 1) * 4 + (i & 1)];
                for (const u32 v : {b >> 4, b & 15}) {
                    const int d = int(hi - v) * 3, n3 = (d + r / 2) / r * r;
                    err += u32(d > n3 ? d - n3 : n3 - d);
                }
            }
        }
    }
    return texels ? err * 256 / 3 / texels : 0;
}

struct Fit {
    u32 shift = 0, levels = 0;  // 0: it does not fit
    u32 gcBytes = 0;
};
u32 nvLevelBytes(u32 fmt, u32 w, u32 h) { return fmt == 1 ? w * h : std::max(1u, w / 4) * std::max(1u, h / 4) * 8; }
Fit fitInPlace(u32 addr, u32 fmt, u32 w, u32 h, u32 levels) {
    Fit f;
    f.shift = (0u - addr) & 127;
    u32 nv = 0;
    for (u32 l = 0, lw = w, lh = h; l < levels; l++) f.gcBytes += levelBytes(fmt, lw, lh), lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
    for (u32 l = 0, lw = w, lh = h; l < levels; l++) {
        nv += nvLevelBytes(fmt, lw, lh);
        if (f.shift + nv <= f.gcBytes) f.levels = l + 1;
        lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
    }
    // A large one without mipmap levels to give up: its last blocks (12 at most, a corner of 48 x 4
    // texels) show what lies behind it. Raid on Bespin has two of half a megabyte.
    if (fmt != 1 && levels == 1 && !f.levels && w * h >= 512 * 512) f.levels = 1;
    return f;
}

void convertInPlace(u8* mem, u32 fmt, u32 w, u32 h, const Fit& f) {
    alignas(8) static u8 tail[8192], line[4096 + 8], made[4096 + 8];
    // the levels up to 64 x 64 through a copy: their sizes start to differ there
    u32 first = 0, firstAt = 0;
    {
        u32 lw = w, lh = h;
        while (first < f.levels && lw * lh > 4096) firstAt += levelBytes(14, lw, lh), first++, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
    }
    const u32 tailBytes = std::min<u32>(f.gcBytes - firstAt, sizeof tail);
    memcpy(tail, mem + firstAt, tailBytes);
    const auto rowOf = [&](const u8* s, u32 tilesX) {  // a row of tiles in s to two rows of blocks in made
        u32 *a = reinterpret_cast<u32*>(made), *b = a + tilesX * 4;
        for (u32 t = 0; t < tilesX; t++, s += 32, a += 4, b += 4) {
            if (fmt == 14) {
                const u32* q = reinterpret_cast<const u32*>(s);
                const auto block = [](const u32* q, u32* o) {
                    const u32 c = q[0];
                    o[0] = ((c & 0x00FF00FFu) << 8) | ((c >> 8) & 0x00FF00FFu);
                    o[1] = dxtBits(q[1]);
                };
                block(q, a), block(q + 2, a + 2), block(q + 4, b), block(q + 6, b + 2);
            } else {
                greyBlock(s, a), greyBlock(s + 2, a + 2), greyBlock(s + 16, b), greyBlock(s + 18, b + 2);
            }
        }
    };
    u32 at = firstAt;
    for (int l = int(first) - 1; l >= 0; l--) {
        const u32 lw = std::max(1u, w >> l), lh = std::max(1u, h >> l), tilesX = (lw + 7) / 8, row = tilesX * 32;
        at -= levelBytes(14, lw, lh);
        for (int r = int((lh + 7) / 8) - 1; r >= 0; r--) {
            memcpy(line, mem + at + r * row, row);
            rowOf(line, tilesX);
            // (a level 4 texels high has one row of blocks; 4 wide does not come here)
            stream(mem + f.shift + at + r * row, made, std::min(row, f.gcBytes - (f.shift + at + r * row)));
        }
    }
    const u8* s = tail;
    u8* d = mem + f.shift + firstAt;
    for (u32 l = first; l < f.levels; l++) {
        const u32 lw = std::max(1u, w >> l), lh = std::max(1u, h >> l), tilesX = (lw + 7) / 8;
        const u32 bx = std::max(1u, lw / 4), by = std::max(1u, lh / 4);
        for (u32 r = 0; r * 2 < by; r++) {
            rowOf(s + r * tilesX * 32, tilesX);
            stream(d, made, bx * 8), d += bx * 8;
            if (r * 2 + 1 < by) stream(d, made + tilesX * 16, bx * 8), d += bx * 8;
        }
        s += levelBytes(14, lw, lh);
    }
}

// I8 to swizzled Y8: a tile of 8 x 4 texels is 32 bytes in both, so the tiles change places in rings
void swizzleInPlace(u8* mem, u32 w, u32 h, const Fit& f) {
    static u16 inner[32];
    static u32 done[1024 * 1024 / 32 / 32];
    if (!inner[31])
        for (u32 i = 0; i < 32; i++) inner[i] = u16(swizzle(i & 7, i >> 3, 8, 8));
    alignas(8) static u8 tail[8192];
    u32 at = 0, l = 0, lw = w, lh = h;
    for (; l < f.levels && lw * lh > 1024 && lw >= 8 && lh >= 8; l++) {
        u8* const base = mem + at;
        const u32 tiles = lw * lh / 32, across = lw / 8;
        memset(done, 0, (tiles + 31) / 32 * 4);
        for (u32 first = 0; first < tiles; first++) {
            if (done[first >> 5] >> (first & 31) & 1) continue;
            u8 held[32], next[32];
            memcpy(held, base + 32 * first, 32);
            u32 from = first;
            do {
                const u32 to = swizzle((from % across) * 8, (from / across) * 4, lw, lh) / 32;
                memcpy(next, base + 32 * to, 32);
                u8* d = base + 32 * to;
                for (int i = 0; i < 32; i++) d[inner[i]] = held[i];
                memcpy(held, next, 32);
                done[to >> 5] |= 1u << (to & 31);
                from = to;
            } while (from != first);
        }
        at += lw * lh, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
    }
    // the small ones through a copy: from 4 texels on they are smaller than their tiles
    const u32 firstAt = at, left = std::min<u32>(f.gcBytes - at, sizeof tail);
    memcpy(tail, mem + at, left);
    if (f.shift) memmove(mem + f.shift, mem, firstAt);
    const u8* s = tail;
    u8* d = mem + f.shift + firstAt;
    for (; l < f.levels; l++) {
        swizzleLevel<u8>(cI8, 1, s, lw, lh, d);
        s += levelBytes(1, lw, lh), d += lw * lh, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
    }
}

// The texture at addr, if it was converted where it is
u64 placeKey(u32 addr, u32 image0) { return (1ull << 62) | (u64(addr) << 26) | (image0 & 0xFFFFFF); }
const Tex* foundInPlace(u32 addr, u32 fmt, u32 image0, u32 w, u32 h, u32 levels) {
    Entry* e = find(placeKey(addr, image0));
    if (e) {
        if (changed(*e, addr, e->bytes)) {  // something else was loaded there
            s_inPlace--, s_inPlaceBytes -= e->bytes;
            drop(int(e - s_entries));
            e = nullptr;
        }
        if (e) {
            if (levels > e->gxW) {
                static int logs = 0;
                if (logs++ < 20) logf("tex", "%08X fmt %u %ux%u: %u levels, was converted with %u", addr, fmt, w, h, levels, e->gxW);
            }
            e->lastUse = s_frame, e->tick = ++s_tick;
            return &e->tex;
        }
    }
    return nullptr;
}

// Converts it there; nullptr: it cannot be
const Tex* inPlace(u32 addr, u32 fmt, u32 image0, u32 w, u32 h, u32 levels) {
    const u64 key = placeKey(addr, image0);
    Fit f = fitInPlace(addr, fmt, w, h, levels);
    if (!f.levels || (levels > 1 && f.levels < 2)) return nullptr;
    u8* mem = physPtr(addr, f.gcBytes);
    if (!mem) return nullptr;
    const u32 sum = sumOf(mem, f.gcBytes), dims = image0 & 0xFFFFFF;
    const Converted* was = nullptr;
    for (const Converted& c : s_converted)
        if (c.sum == sum && c.dims == dims && c.levels) was = &c;
    if (!was && fmt == 0) {
        const u32 err = greyError(mem, w, h);
        static int logs = 0;
        if (logs++ < 60) logf("tex", "%08X I4 %ux%u: error %u", addr, w, h, err);
        if (err > 110) return nullptr;
    }
    // what was there before is gone
    for (int i = 0; i < kEntries; i++) {
        Entry& o = s_entries[i];
        if (o.kind != kInPlace || o.addr >= addr + f.gcBytes || addr >= o.addr + o.bytes) continue;
        const u8* s = physPtr(o.addr, o.bytes);
        if (s && sumOf(s, o.bytes) == o.sum) {
            static int logs = 0;
            if (logs++ < 40) logf("tex", "%08X fmt %u %ux%u overlaps the converted %08X fmt %u, %u bytes", addr, fmt, w, h, o.addr, o.gxFormat, o.bytes);
        }
        s_inPlace--, s_inPlaceBytes -= o.bytes;
        drop(i);
    }
    int slot;
    while ((slot = freeEntry()) < 0)
        if (!evictOne(true)) return nullptr;
    if (was) {
        static int logs = 0;
        if (logs++ < 40) logf("tex", "%08X fmt %u %ux%u is a converted texture moved (shift %u, now %u)", addr, fmt, w, h, was->shift, f.shift);
        if (was->shift != f.shift) {
            u32 n = 0;
            for (u32 l = 0; l < f.levels; l++) n += nvLevelBytes(fmt, std::max(1u, w >> l), std::max(1u, h >> l));
            std::vector<u8> t(mem + was->shift, mem + was->shift + n);
            stream(mem + f.shift, t.data(), n & ~7u);
        }
    } else if (fmt == 1) {
        swizzleInPlace(mem, w, h, f);
    } else {
        convertInPlace(mem, fmt, w, h, f);
    }
    // What the game wrote is in the cache, and a Pentium III may keep what stream() writes there too
    // when it holds the line already: the GPU must find it all in memory. (Only while loading.)
    __asm__ volatile("wbinvd");
    Entry& n = s_entries[slot];
    n = Entry{};
    n.key = key;
    n.kind = kInPlace;
    n.lastUse = n.checked = s_frame;
    n.addr = addr, n.bytes = f.gcBytes;
    n.gxFormat = fmt, n.gxW = levels;
    n.sum = sumOf(mem, f.gcBytes);
    n.gens = gensOf(addr, f.gcBytes);
    s16& b = s_buckets[bucketOf(key)];
    n.next = b;
    b = s16(slot);
    s_entryCount++;
    s_inPlace++, s_inPlaceBytes += f.gcBytes;
    s_uploads++;
    s_uploadBytes += f.gcBytes;
    s_converted[s_convertedNext++ % 1024] = {n.sum, dims, u8(f.shift), u8(levels)};
    n.tex.offset = g_mem1Phys + addr + f.shift;
    n.tex.levels = u8(f.levels);
    n.tex.format = formatReg(fmt == 1 ? 0x01 : 0x0C, w, h, f.levels, false);
    n.tex.rect = (w << 16) | h;
    if (fmt == 14) n.tex.hole = holeColor(mem + f.shift, w * h / 16, false);
    noteHoles(addr, n.tex.hole);
    return &n.tex;
}

}  // namespace

u32 g_texHoleGen = 0;
void (*g_texBeforeWait)() = nullptr;
bool texHoled(u32 image3) {
    const u32 a = (image3 & 0x1FFFFF) << 5, h = holedHash(a);
    if (!(s_holedFilter[h >> 5] >> (h & 31) & 1)) return false;
    for (const Holed& e : s_holed)
        if (e.addr == a) return e.color != 0;
    return false;
}

Tex s_white, s_black;
const Tex* texWhite() { return &s_white; }

bool texInit(u32 poolBytes) {
    s_pool = static_cast<u8*>(MmAllocateContiguousMemoryEx(poolBytes, 0, 0x03FFAFFF, 0, PAGE_READWRITE | PAGE_WRITECOMBINE));
    if (!s_pool) return false;
    s_granules = poolBytes / kGranule;
    s_bits.assign((s_granules + 31) / 32, 0);
    for (s16& b : s_buckets) b = -1;
    s_bits[0] = 1, s_usedGranules = 1;  // (the first granule stays taken)
    memset(s_pool, 0xFF, kGranule);
    s_white.offset = u32(uintptr_t(s_pool)) & 0x03FFFFFF;
    s_white.format = formatReg(0x01, 8, 8, 1, false);
    s_white.rect = 8 << 16 | 8;
    memset(s_pool + 128, 0, 64);
    s_black = s_white;
    s_black.offset += 128;
    s_black.format = formatReg(0x00, 8, 8, 1, false);  // (no alpha of its own)
    for (int r = 1; r < 16; r++)
        for (int d = 0; d <= r; d++) {
            static const u8 kIndex[4] = {0, 2, 3, 1};  // from the maximum down
            s_dxtIndex[r][d] = kIndex[(d * 6 + r) / (2 * r)];
        }
    return true;
}

void texTlutLoad(u32 tmem, u32 addr, u32 entries) {
    Tlut* t = nullptr;
    for (Tlut& e : s_tluts)
        if (e.tmem == tmem) t = &e;
    if (!t) t = &s_tluts[s_tlutNext++ % 64];
    t->tmem = tmem;
    t->addr = addr;
    t->entries = entries;
    const u8* s = physPtr(addr, entries * 2);
    u32 h = entries;
    if (s)
        for (u32 i = 0; i < entries / 2; i++) h = ((h << 5) | (h >> 27)) * 0x85EBCA77u + reinterpret_cast<const u32*>(s)[i];
    t->sum = h;
}

void texFrameEnd(u32 fence) {
    s_fences[s_frame & 3] = fence;
    s_frame++;
}
void texInvalidate() {}

void texLend(void* memory, u32 phys, u32 bytes) {
    s_more = s_granules;
    s_pool2 = static_cast<u8*>(memory), s_pool2Phys = phys;
    s_granules += 1 + bytes / kGranule;
    s_bits.resize((s_granules + 31) / 32, 0);
    s_bits[s_more >> 5] |= 1u << (s_more & 31);
    s_usedGranules++;
}
bool texGiveBack(bool anyway) {
    if (s_more == ~0u) return true;
    const auto there = [](const Entry& e) { return e.kind != kFree && e.kind != kInPlace && e.at > s_more; };
    if (!anyway)
        for (const Entry& e : s_entries)
            if (there(e) && e.kind == kCopy && s_frame - e.lastUse < 16) return false;
    for (int i = 0; i < kEntries; i++)
        if (there(s_entries[i])) drop(i);
    s_bits[s_more >> 5] &= ~(1u << (s_more & 31));
    s_usedGranules--;
    s_granules = s_more, s_more = ~0u;
    s_bits.resize((s_granules + 31) / 32);
    s_next = 1;
    return true;
}

Tlut texPalette(u32 tlutReg) {
    const Tlut* t = tlutOf(tlutReg);
    return t ? *t : Tlut{};
}
const Tex* texGetWith(const Tlut& palette, u32 image0, u32 image3, u32 tlutReg, u32 levels) {
    Tlut* const t = const_cast<Tlut*>(tlutOf(tlutReg));
    if (!t || palette.tmem != t->tmem) return nullptr;
    const Tlut was = *t;
    *t = palette;
    const Tex* const x = texGet(image0, image3, tlutReg, levels);
    *t = was;
    return x;
}
bool texStays(const Tex& t) {
    const u32 at = u32(reinterpret_cast<const u8*>(&t) - reinterpret_cast<const u8*>(s_entries));
    return at < sizeof s_entries && s_entries[at / sizeof(Entry)].kind == kInPlace;
}
const Tex* texGet(u32 image0, u32 image3, u32 tlutReg, u32 levels) {
    const u32 addr = (image3 & 0x1FFFFF) << 5, fmt = (image0 >> 20) & 15;
    const u32 w = (image0 & 0x3FF) + 1, h = ((image0 >> 10) & 0x3FF) + 1;
    if (!addr) return nullptr;
    // The frame buffer itself, which the front end fades out of on its way to the briefing room: what is shown never
    // gets to the game's memory here, so that has only junk (the PC port has the black picture of the boot there)
    if (fmt == 4 && w == 640 && viIsFramebuffer(addr)) return &s_black;
    const bool pal = fmt >= 8 && fmt <= 10;
    const bool p2 = pow2(w) && pow2(h);
    if (!p2 && fmt != 14) levels = 1;
    levels = std::min(levels, log2of(std::max(w, h)) + 1);

    // rendered by the game?
    if (Entry* c = find((1ull << 63) | addr)) {
        if (changed(*c, addr, c->bytes)) {  // the game loaded something else there
            drop(int(c - s_entries));
            c = nullptr;
        }
        if (c) {
            c->lastUse = s_frame, c->tick = ++s_tick;
            return &c->tex;
        }
    }

    const bool stays = (fmt == 14 || fmt == 0 || (fmt == 1 && levels > 1 && w * h >= 128 * 128)) && p2 && w >= 8 && h >= 8 && g_mem1Phys;
    if (stays)
        if (const Tex* x = foundInPlace(addr, fmt, image0, w, h, levels)) return x;

    const Tlut* t = nullptr;
    u32 tlutFmt = 0;
    if (pal) {
        t = tlutOf(tlutReg);
        if (!t) return nullptr;
        tlutFmt = (tlutReg >> 10) & 3;
    }
    const bool expand = pal && (!p2 || fmt == 10);  // paletted texels as colors
    u64 key = (u64(addr) << 26) ^ (u64(image0 & 0xFFFFFF) << 2) ^ levels;
    if (expand) key ^= u64(t->sum) << 30;

    u32 bytes = 0;
    for (u32 l = 0, lw = w, lh = h; l < levels; l++) {
        bytes += levelBytes(fmt, lw, lh);
        lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
    }
    Entry* e = find(key);
    if (e) {
        if (changed(*e, addr, bytes)) {
            if (idle(*e)) {  // (same size: converted in place below)
                drop(int(e - s_entries));
            } else {  // the GPU may still read it: a new one, this one goes when it is done
                unlink(int(e - s_entries));
                e->key = ~u64(0) - u32(e - s_entries);
                s16& b = s_buckets[bucketOf(e->key)];
                e->next = b;
                b = s16(e - s_entries);
            }
            e = nullptr;
        }
        if (e) {
            e->lastUse = s_frame, e->tick = ++s_tick;
            if (pal && !expand) e->tex.palette = paletteFor(*t, tlutFmt, fmt == 8 ? 32 : 256);
            return &e->tex;
        }
    }

    if (stays)  // (only now: looking whether it can takes a while, and those that cannot are in the pool)
        if (const Tex* x = inPlace(addr, fmt, image0, w, h, levels)) return x;

    const u8* src = physPtr(addr, bytes);
    if (!src) return nullptr;
    if (levels == 1) src = buttonsPicture(fmt, w, h, src);
    Conv c;
    u32 color, bpp;
    bool linear = !p2;
    switch (fmt) {
    case 0: c = cI4, color = linear ? 0x1B : 0x01, bpp = 1; break;
    case 1: c = cI8, color = linear ? 0x1B : 0x01, bpp = 1; break;
    case 2: c = cIA4, color = linear ? 0x20 : 0x1A, bpp = 2; break;
    case 3: c = cIA8, color = linear ? 0x20 : 0x1A, bpp = 2; break;
    case 4: c = c565, color = linear ? 0x11 : 0x05, bpp = 2; break;
    case 5: {
        bool opaque = true, cutout = true;
        for (const u16 *p = reinterpret_cast<const u16*>(src), *end = p + bytes / 2; p < end; p++) {
            const u32 v = *p;  // (big-endian: the top byte is the low one)
            if (v & 0x80) continue;
            opaque = false;
            const u32 a = (v >> 4) & 7;
            if (a != 0 && a != 7) {
                cutout = false;
                break;
            }
        }
        bpp = 2;
        if (opaque) c = c5A3_X555, color = linear ? 0x1C : 0x03;
        else if (cutout) c = c5A3_1555, color = linear ? 0x10 : 0x02;
        else c = c5A3_4444, color = linear ? 0x1D : 0x04;
        break;
    }
    case 6:
        c = c8888, color = linear ? 0x12 : 0x06, bpp = 4;
        if (!linear && w >= 64 && h >= 64 && levels == 1) color = 0x0F;
        break;
    case 8: case 9: case 10:
        if (expand) c = cPal32, color = linear ? 0x12 : 0x06, bpp = 4;
        else c = fmt == 8 ? cC4 : cC8, color = 0x0B, bpp = 1;
        break;
    case 14: c = cI4, color = 0x0C, bpp = 0, linear = false; break;
    default: return nullptr;
    }

    u32 W = w, H = h, need = 0, pitch = 0;
    if (fmt == 14) {
        while (!pow2(W)) W += W & (0u - W);
        while (!pow2(H)) H += H & (0u - H);
        W = std::max(W, 4u), H = std::max(H, 4u);
        if (W != w || H != h) levels = 1;
        for (u32 l = 0, lw = W, lh = H; l < levels; l++)
            need += std::max(1u, lw / 4) * std::max(1u, lh / 4) * 8, lw /= 2, lh /= 2;
    } else if (linear) {
        pitch = (w * bpp + 63) & ~63u;
        need = pitch * h;
    } else if (color == 0x0F) {
        need = w * h;
    } else {
        for (u32 l = 0, lw = w, lh = h; l < levels; l++) need += lw * lh * bpp, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
    }
    e = allocate(key, need, kTexture);
    if (!e) {
        static int logs = 0;
        if (logs++ < 8) logf("gfx", "no room for a %ux%u texture (%u KiB)", w, h, need >> 10);
        return nullptr;
    }
    u8* dst = memoryOf(*e);
    std::vector<u32> palette;
    if (expand) {
        palette.assign(fmt == 10 ? 16384 : 256, 0);
        if (const u8* ps = physPtr(t->addr, t->entries * 2)) convertPalette(ps, std::min<u32>(t->entries, palette.size()), tlutFmt, palette.data());
        s_pal32 = palette.data();
    }
    if (fmt == 14) {
        const u8* s = src;
        u8* d = dst;
        for (u32 l = 0, lw = w, lh = h, LW = W, LH = H; l < levels; l++) {
            dxtLevel(s, lw, lh, LW, LH, d);
            s += levelBytes(14, lw, lh);
            d += std::max(1u, LW / 4) * std::max(1u, LH / 4) * 8;
            lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2), LW = std::max(1u, LW / 2), LH = std::max(1u, LH / 2);
        }
    } else if (color == 0x0F) {
        dxt5Level(src, w, h, reinterpret_cast<u32*>(dst));
    } else if (linear) {
        if (bpp == 1) linearLevel<u8>(c, fmt, src, w, h, dst, pitch);
        else if (bpp == 2) linearLevel<u16>(c, fmt, src, w, h, dst, pitch);
        else linearLevel<u32>(c, fmt, src, w, h, dst, pitch);
    } else {
        const u8* s = src;
        u8* d = dst;
        for (u32 l = 0, lw = w, lh = h; l < levels; l++) {
            if (bpp == 1) swizzleLevel<u8>(c, fmt, s, lw, lh, d);
            else if (bpp == 2) swizzleLevel<u16>(c, fmt, s, lw, lh, reinterpret_cast<u16*>(d));
            else swizzleLevel<u32>(c, fmt, s, lw, lh, reinterpret_cast<u32*>(d));
            s += levelBytes(fmt, lw, lh);
            d += lw * lh * bpp;
            lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
        }
    }
    if (w >= 256 && fmt != 14) {
        static int logs = 0;
        if (logs++ < 40) logf("tex", "%08X fmt %u %ux%u levels %u", addr, fmt, w, h, levels);
    }
    s_uploads++;
    s_uploadBytes += need;
    e->addr = addr;
    e->bytes = bytes;
    e->sum = sumOf(src, bytes);
    e->gens = gensOf(addr, bytes);
    e->checked = s_frame;
    Tex& x = e->tex;
    x.levels = u8(levels);
    x.linear = linear;
    x.format = formatReg(color, W, H, levels, linear);
    x.pitchReg = pitch << 16;
    x.rect = (w << 16) | h;
    if (fmt == 14) x.hole = holeColor(src, ((w + 7) & ~7u) * ((h + 7) & ~7u) / 16, true), noteHoles(addr, x.hole);
    if (linear) x.su = float(w), x.sv = float(h), x.scaled = true;
    else if (W != w || H != h) x.su = float(w) / float(W), x.sv = float(h) / float(H), x.scaled = true;
    if (pal && !expand) x.palette = paletteFor(*t, tlutFmt, fmt == 8 ? 32 : 256);
    return &x;
}

const Tex* texCopyTarget(u32 addr, u32 w, u32 h, u32 bpp, bool depth, u32 gxFormat, u32 gxW, u32 gxH, u32& row) {
    row = 0;
    // the lower part of a picture copied in pieces (a screen drawn in two passes)?
    const GxFormat& f = kGx[gxFormat & 15];
    const u32 tileRow = ((gxW + f.tileW - 1) / f.tileW) * f.tileBytes;
    static s16 s_copies[kEntries];  // the entries that are copies, looked up again when there have been changes
    static u32 count = 0, of = ~0u;
    if (of != s_changes) {
        of = s_changes, count = 0;
        for (Entry& e : s_entries)
            if (e.kind == kCopy) s_copies[count++] = s16(&e - s_entries);
    }
    for (u32 i = 0; i < count; i++) {
        Entry& e = s_entries[s_copies[i]];
        if (e.kind != kCopy || e.gxFormat != gxFormat || e.gxW != gxW || addr < e.addr || addr >= e.addr + e.bytes) continue;
        if (s_frame - e.copied > 1) continue;  // (its memory may be something else by now)
        if (addr == e.addr && (gxH >= e.gxH || e.copied != s_frame)) continue;  // (over the top of one just made: a piece as well)
        if ((addr - e.addr) % tileRow || e.tex.rect >> 16 != w) continue;
        row = (addr - e.addr) / tileRow * f.tileH;
        e.lastUse = s_frame, e.tick = ++s_tick;
        return &e.tex;
    }
    const u64 key = (1ull << 63) | addr;
    const u32 pitch = (w * bpp / 8 + 63) & ~63u;
    Entry* e = find(key);
    if (e && (e->tex.rect != ((w << 16) | h) || (e->tex.pitchReg >> 16) != pitch)) {
        if (!idle(*e)) g_texBeforeWait(), r2gpu_wait(e->lastUse == s_frame ? r2gpu_fence() : s_fences[e->lastUse & 3]);
        drop(int(e - s_entries));
        e = nullptr;
    }
    if (!e) {
        e = allocate(key, pitch * h, kCopy);
        if (!e) return nullptr;
        e->tex.linear = e->tex.scaled = true;
        e->tex.bytesPerPixel = u8(bpp / 8);
        e->tex.pitchReg = pitch << 16;
        e->tex.rect = (w << 16) | h;
        e->tex.su = float(w);
        e->tex.sv = float(h);
    }
    e->tex.format = formatReg(depth ? 0x30 : bpp == 32 ? 0x12 : bpp == 8 ? 0x1B : 0x11, w, h, 1, true);
    e->addr = addr;
    e->copied = s_frame;
    e->gxFormat = gxFormat, e->gxW = gxW, e->gxH = gxH;
    e->bytes = levelBytes(gxFormat & 15, gxW, gxH);
    const u8* s = physPtr(addr, e->bytes);
    e->sum = s ? sumOf(s, e->bytes) : 0;
    e->gens = gensOf(addr, e->bytes);
    e->checked = s_frame;
    e->lastUse = s_frame, e->tick = ++s_tick;
    return &e->tex;
}

TexStats texStats() {
    return {s_usedGranules * kGranule, s_granules * kGranule, u32(s_entryCount), s_uploads, s_uploadBytes, s_evictions, s_inPlace, s_inPlaceBytes};
}

}  // namespace rt::nv
