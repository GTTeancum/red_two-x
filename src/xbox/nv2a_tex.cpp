// GX textures on the NV2A (see nv2a_tex.h).
//
// The GameCube stores textures big-endian in small tiles; the NV2A wants power-of-two textures
// swizzled (Morton order) or DXT blocks, little-endian. Each texture is converted once, square
// by square through a buffer that fits the L1 cache, into one pool of write-combined memory, and
// stays there until the pool needs the room (least recently used first, once the GPU is done
// with it) or the game changed the texels. Formats keep their size where the NV2A has the same
// one, so the pool holds about what the game keeps in its own memory.
#include "nv2a_tex.h"

#include <xboxkrnl/xboxkrnl.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "nv2a_kit.h"
#include "../runtime/runtime.h"

extern "C" {
#include <pbkit/nv_regs.h>
}

namespace rt::nv {
namespace {

constexpr u32 kGranule = 512;
u8* s_pool = nullptr;
u32 s_granules = 0;
std::vector<u32> s_bits;  // a bit a granule: taken
u32 s_next = 0;           // where the last search ended
u32 s_usedGranules = 0;

enum Kind : u8 { kFree, kTexture, kPalette, kCopy };
struct Entry {
    Tex tex;
    u64 key = 0;
    u32 addr = 0, bytes = 0;     // in guest memory
    u32 at = 0, count = 0;       // in the pool, granules
    u32 sum = 0;                 // of the texels when converted
    u32 checked = 0;             // frame the texels were last looked at
    u32 lastUse = 0;             // frame
    Kind kind = kFree;
    s16 next = -1;               // hash chain
    u32 gxFormat = 0, gxW = 0, gxH = 0;  // kCopy: what the game thinks is there
};
constexpr int kEntries = 1024, kBuckets = 1024;
Entry s_entries[kEntries];
s16 s_buckets[kBuckets];
int s_entryCount = 0;
u32 s_frame = 1;
u32 s_fences[4] = {};  // of the last frames, by frame & 3
u32 s_uploads = 0, s_uploadBytes = 0, s_evictions = 0;

struct Tlut {
    u32 tmem = ~0u, addr = 0, entries = 0, sum = 0;
};
Tlut s_tluts[64];
u32 s_tlutNext = 0;

inline u32 bucketOf(u64 key) { return (u32(key ^ (key >> 21) ^ (key >> 43)) * 0x9E3779B1u) >> 22; }

void unlink(int i) {
    s16* p = &s_buckets[bucketOf(s_entries[i].key)];
    while (*p >= 0 && *p != i) p = &s_entries[*p].next;
    if (*p == i) *p = s_entries[i].next;
}

void drop(int i) {
    Entry& e = s_entries[i];
    unlink(i);
    for (u32 g = e.at; g < e.at + e.count; g++) s_bits[g >> 5] &= ~(1u << (g & 31));
    s_usedGranules -= e.count;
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
    int best = -1;
    for (int i = 0; i < kEntries; i++) {
        const Entry& e = s_entries[i];
        if (e.kind == kFree || e.lastUse == s_frame) continue;
        if (best < 0 || s_frame - e.lastUse > s_frame - s_entries[best].lastUse) best = i;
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
    e.lastUse = s_frame;
    e.tex.offset = (u32(uintptr_t(s_pool)) & 0x03FFFFFF) + at * kGranule;
    s16& b = s_buckets[bucketOf(key)];
    e.next = b;
    b = s16(slot);
    s_entryCount++;
    return &e;
}
u8* memoryOf(const Entry& e) { return s_pool + e.at * kGranule; }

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
    e->lastUse = s_frame;
    const u32 length = entries == 256 ? 0 : 3;  // 256 or 32 entries
    return e->tex.offset | (length << 2);
}

u32 formatReg(u32 color, u32 w, u32 h, u32 levels, bool linear) {
    // context DMA A, no cube map, border from the color register, 2D
    return 1u | (1u << 3) | (2u << 4) | (color << 8) | (levels << 16) |
           (linear ? 0 : (log2of(w) << 20) | (log2of(h) << 24));
}

}  // namespace

bool texInit(u32 poolBytes) {
    s_pool = static_cast<u8*>(MmAllocateContiguousMemoryEx(poolBytes, 0, 0x03FFAFFF, 0, PAGE_READWRITE | PAGE_WRITECOMBINE));
    if (!s_pool) return false;
    s_granules = poolBytes / kGranule;
    s_bits.assign((s_granules + 31) / 32, 0);
    for (s16& b : s_buckets) b = -1;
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

const Tex* texGet(u32 image0, u32 image3, u32 tlutReg, u32 levels) {
    const u32 addr = (image3 & 0x1FFFFF) << 5, fmt = (image0 >> 20) & 15;
    const u32 w = (image0 & 0x3FF) + 1, h = ((image0 >> 10) & 0x3FF) + 1;
    if (!addr) return nullptr;
    const bool pal = fmt >= 8 && fmt <= 10;
    const bool p2 = pow2(w) && pow2(h);
    if (!p2 && fmt != 14) levels = 1;
    levels = std::min(levels, log2of(std::max(w, h)) + 1);

    // rendered by the game?
    if (Entry* c = find((1ull << 63) | addr)) {
        const u8* s = physPtr(addr, 32);
        if (s && c->checked != s_frame) {
            c->checked = s_frame;
            if (c->sum != sumOf(s, c->bytes)) {  // the game loaded something else there
                drop(int(c - s_entries));
                c = nullptr;
            }
        }
        if (c) {
            c->lastUse = s_frame;
            return &c->tex;
        }
    }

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
        if (e->checked != s_frame) {
            e->checked = s_frame;
            const u8* s = physPtr(addr, bytes);
            if (s && sumOf(s, bytes) != e->sum) {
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
        }
        if (e) {
            e->lastUse = s_frame;
            if (pal && !expand) e->tex.palette = paletteFor(*t, tlutFmt, fmt == 8 ? 32 : 256);
            return &e->tex;
        }
    }

    const u8* src = physPtr(addr, bytes);
    if (!src) return nullptr;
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
    case 6: c = c8888, color = linear ? 0x12 : 0x06, bpp = 4; break;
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
    s_uploads++;
    s_uploadBytes += need;
    e->addr = addr;
    e->bytes = bytes;
    e->sum = sumOf(src, bytes);
    e->checked = s_frame;
    Tex& x = e->tex;
    x.levels = u8(levels);
    x.linear = linear;
    x.format = formatReg(color, W, H, levels, linear);
    x.pitchReg = pitch << 16;
    x.rect = (w << 16) | h;
    if (linear) x.su = float(w), x.sv = float(h), x.scaled = true;
    else if (W != w || H != h) x.su = float(w) / float(W), x.sv = float(h) / float(H), x.scaled = true;
    if (pal && !expand) x.palette = paletteFor(*t, tlutFmt, fmt == 8 ? 32 : 256);
    return &x;
}

const Tex* texCopyTarget(u32 addr, u32 w, u32 h, u32 bpp, u32 gxFormat, u32 gxW, u32 gxH) {
    const u64 key = (1ull << 63) | addr;
    const u32 pitch = (w * bpp / 8 + 63) & ~63u;
    Entry* e = find(key);
    if (e && (e->tex.rect != ((w << 16) | h) || (e->tex.pitchReg >> 16) != pitch)) {
        if (!idle(*e)) r2gpu_wait(e->lastUse == s_frame ? r2gpu_fence() : s_fences[e->lastUse & 3]);
        drop(int(e - s_entries));
        e = nullptr;
    }
    if (!e) {
        e = allocate(key, pitch * h, kCopy);
        if (!e) return nullptr;
        e->tex.linear = e->tex.scaled = true;
        e->tex.format = formatReg(bpp == 32 ? 0x12 : 0x11, w, h, 1, true);
        e->tex.pitchReg = pitch << 16;
        e->tex.rect = (w << 16) | h;
        e->tex.su = float(w);
        e->tex.sv = float(h);
    }
    e->addr = addr;
    e->gxFormat = gxFormat, e->gxW = gxW, e->gxH = gxH;
    e->bytes = levelBytes(gxFormat & 15, gxW, gxH);
    const u8* s = physPtr(addr, e->bytes);
    e->sum = s ? sumOf(s, e->bytes) : 0;
    e->checked = s_frame;
    e->lastUse = s_frame;
    return &e->tex;
}

TexStats texStats() {
    return {s_usedGranules * kGranule, s_granules * kGranule, u32(s_entryCount), s_uploads, s_uploadBytes, s_evictions};
}

}  // namespace rt::nv
