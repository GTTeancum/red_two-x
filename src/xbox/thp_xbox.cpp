// The pictures of the game's movies (title, menus, briefings, after a mission): THP, a baseline JPEG each
// without stuffed bytes, 4:2:0. The game unpacks them with paired singles in the locked cache
// (decomp/src/Sdk/THPDecoder.cpp, THPMacroblocks.cpp, THPCosine.hpp), which took four fifths of every
// frame with a movie. Here a whole picture goes from the packed bytes straight to its planes, tiles of 8 x 4
// bytes as the GameCube has them. The transform is the game's (AAN's, single floats), four rows at a time. A pixel
// can differ by one where the game rounds a product together with a sum, and by three in the middle two columns of
// a block: the game's short cut for a row of two numbers has a sign wrong there (R2_THP_CHECK=1 compares).
#include <xmmintrin.h>

#include <cstring>

#include "gen.h"
#include "runtime.h"
#include "table.h"

namespace rt {
namespace {

// Offsets in the game's THPDecoder, whose headers the game has read
enum : u32 {
    kBytes = 0, kHuffman = 0x88, kHuffmanSize = 0xEC, kQuantizers = 0x438, kComponents = 0x838, kComponentSize = 0x2C,
    kScanHeight = 0x76, kHasHuffman = 0x78, kPerRow = 0x8CC, kLinesPerRow = 0x8D4, kFirstLine = 0x8EA, kRestartInterval = 0x8FC, kRestarts = 0x900
};

constexpr int kQuick = 9;  // bits looked up at once

struct Huffman {
    u16 quick[1 << kQuick];  // length << 8 | symbol; 0: a longer code
    s16 whole[1 << kQuick];  // a run and the number behind it where both fit: number << 8 | run << 4 | bits; 0: not
    s32 highest[18];         // by length, moved up to 16 bits, one more than the last code
    s32 offset[17];
    u8 file[16 + 256];       // what it was made from
    u32 fileSize;
};
Huffman s_huffman[4];

void prepare(Huffman& h, const u8* counts, const u8* values, bool ac) {
    u32 total = 0;
    for (int i = 0; i < 16; i++) total += counts[i];
    if (total > 256) total = 256;
    if (h.fileSize == 16 + total && !memcmp(h.file, counts, 16) && !memcmp(h.file + 16, values, total)) return;
    memcpy(h.file, counts, 16);
    memcpy(h.file + 16, values, total);
    h.fileSize = 16 + total;
    memset(h.quick, 0, sizeof h.quick);
    memset(h.whole, 0, sizeof h.whole);
    s32 code = 0;
    u32 at = 0;
    for (int length = 1; length <= 16; length++, code <<= 1) {
        h.offset[length] = s32(at) - code;
        for (u32 i = 0; i < counts[length - 1] && at < total; i++, at++, code++)
            if (length <= kQuick)
                for (u32 k = 0; k < 1u << (kQuick - length); k++) h.quick[(u32(code) << (kQuick - length) | k) & ((1 << kQuick) - 1)] = u16(length << 8 | h.file[16 + at]);
        h.highest[length] = code << (16 - length);
    }
    h.highest[17] = 0x7FFFFFFF;
    if (!ac) return;
    for (u32 bits = 0; bits < 1u << kQuick; bits++) {
        const int length = h.quick[bits] >> 8, size = h.quick[bits] & 15, run = h.quick[bits] >> 4 & 15;
        if (!length || !size || length + size > kQuick) continue;
        int n = int(bits >> (kQuick - length - size)) & ((1 << size) - 1);
        if (n < 1 << (size - 1)) n -= (1 << size) - 1;
        h.whole[bits] = s16(n * 256 | run << 4 | (length + size));
    }
}

struct Bits {
    const u8* bytes;
    u32 at;  // in bits
    // (25 good ones at least)
    u32 top() const {
        u32 w;
        memcpy(&w, bytes + (at >> 3), 4);
        return __builtin_bswap32(w) << (at & 7);
    }
};

inline u32 symbolOf(const Huffman& h, Bits& b, u32 top) {
    if (const u32 q = h.quick[top >> (32 - kQuick)]) {
        b.at += q >> 8;
        return q & 0xFF;
    }
    const s32 code = s32(top >> 16);
    int length = kQuick + 1;
    while (code >= h.highest[length]) length++;
    if (length > 16) return b.at += 16, 0;  // (broken: nothing has this code)
    b.at += u32(length);
    return h.file[16 + u8((code >> (16 - length)) + h.offset[length])];
}
inline s32 numberOf(Bits& b, u32 size) {
    const u32 top = b.top();
    b.at += size;
    s32 n = s32(top >> (32 - size));
    if (s32(top) >= 0) n -= (1 << size) - 1;
    return n;
}

// JPEG's zigzag order with columns for rows: the first pass goes along the rows, four of them in a register
alignas(16) const u8 kOrder[80] = {
     0,  8,  1,  2,  9, 16, 24, 17, 10,  3,  4, 11, 18, 25, 32, 40,
    33, 26, 19, 12,  5,  6, 13, 20, 27, 34, 41, 48, 56, 49, 42, 35,
    28, 21, 14,  7, 15, 22, 29, 36, 43, 50, 57, 58, 51, 44, 37, 30,
    23, 31, 38, 45, 52, 59, 60, 53, 46, 39, 47, 54, 61, 62, 55, 63,
    63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63,
};

alignas(16) float s_block[64];
alignas(16) float s_quantizers[3][64];  // in the order of kOrder's numbers, an eighth of the game's

typedef __m128 V;
#define ALL(x) _mm_set1_ps(x)

// Eight numbers of four rows (or columns) at once. Few: those from the fifth on are 0.
template <bool Few>
inline void transform(const V in[8], V out[8], V bias) {
    const V sqrt2 = ALL(1.41421356f), c2 = ALL(1.847759f), c3 = ALL(1.08239220f), c4 = ALL(2.61312593f);
    V sum04, dif04, sum26, even, m0, m1, m2, m3;
    if (Few) {
        sum04 = dif04 = in[0] + bias;
        sum26 = in[2];
        even = in[2] * sqrt2 - in[2];
        const V a1 = in[1], a3 = in[3];
        const V z = (a1 - a3) * c2;
        m0 = a3 + a1;
        m1 = z + a3 * c4 - m0;
        m2 = (a1 - a3) * sqrt2 - m1;
        m3 = a1 * c3 - z + m2;
    } else {
        const V a0 = in[0] + bias;
        sum04 = a0 + in[4], dif04 = a0 - in[4];
        sum26 = in[2] + in[6];
        even = (in[2] - in[6]) * sqrt2 - sum26;
        const V sum35 = in[5] + in[3], dif53 = in[5] - in[3], sum17 = in[7] + in[1], dif17 = in[1] - in[7];
        const V z = (dif17 + dif53) * c2;
        m0 = sum17 + sum35;
        m1 = z - dif53 * c4 - m0;
        m2 = (sum17 - sum35) * sqrt2 - m1;
        m3 = dif17 * c3 - z + m2;
    }
    const V a = sum04 + sum26, b = dif04 + even, c = dif04 - even, d = sum04 - sum26;
    out[0] = a + m0, out[7] = a - m0;
    out[1] = b + m1, out[6] = b - m1;
    out[2] = c + m2, out[5] = c - m2;
    out[3] = d - m3, out[4] = d + m3;
}

inline __m64 words(V v) { return _mm_packs_pi32(_mm_cvttps_pi32(v), _mm_cvttps_pi32(_mm_movehl_ps(v, v))); }

// The block to 8 x 8 bytes: four lines at top, four at bottom
template <bool Few>
void show(u8* top, u8* bottom) {
    const V* const s = reinterpret_cast<const V*>(s_block);
    alignas(16) V rows[2][8], out[2][8];  // [left, right half of the picture][line]
    const V none = _mm_setzero_ps();
    for (int half = 0; half < (Few ? 1 : 2); half++) {
        const V in[8] = {s[half], s[2 + half], s[4 + half], s[6 + half], s[8 + half], s[10 + half], s[12 + half], s[14 + half]};
        V o[8];
        transform<Few>(in, o, none);
        _MM_TRANSPOSE4_PS(o[0], o[1], o[2], o[3]);
        _MM_TRANSPOSE4_PS(o[4], o[5], o[6], o[7]);
        for (int i = 0; i < 4; i++) rows[0][4 * half + i] = o[i], rows[1][4 * half + i] = o[4 + i];
    }
    const V bias = ALL(128.0f);
    transform<Few>(rows[0], out[0], bias);
    transform<Few>(rows[1], out[1], bias);
    for (int i = 0; i < 4; i++) {
        *reinterpret_cast<__m64*>(top + 8 * i) = _mm_packs_pu16(words(out[0][i]), words(out[1][i]));
        *reinterpret_cast<__m64*>(bottom + 8 * i) = _mm_packs_pu16(words(out[0][4 + i]), words(out[1][4 + i]));
    }
}

struct Plane {
    const Huffman *dc, *ac;
    const float* q;
    s16 last;
};

inline void block(Bits& b, Plane& p, u8* top, u8* bottom) {
    if (const u32 size = symbolOf(*p.dc, b, b.top()) & 15) p.last = s16(p.last + numberOf(b, size));
    bool some = false;
    u32 i = 1, most = 0;
    const Huffman& h = *p.ac;
    while (i < 64) {
        const u32 bits = b.top();
        s32 n;
        if (const s32 w = h.whole[bits >> (32 - kQuick)]) {
            i += u32(w) >> 4 & 15;
            b.at += u32(w) & 15;
            n = w >> 8;
        } else {
            const u32 symbol = symbolOf(h, b, bits), size = symbol & 15;
            if (!size) {
                if (symbol != 0xF0) break;
                i += 16;
                continue;
            }
            i += symbol >> 4;
            n = numberOf(b, size);
        }
        if (!some) {
            some = true;
            const V none = _mm_setzero_ps();
            for (int k = 0; k < 64; k += 4) _mm_store_ps(s_block + k, none);
        }
        const u32 to = kOrder[i];
        s_block[to] = float(n) * p.q[to];
        most = i++;
    }
    const float mean = float(p.last) * p.q[0];
    if (!some) {
        const float v = mean + 128.0f;
        const u32 all = (v >= 255.0f ? 255u : v > 0.0f ? u32(s32(v)) : 0u) * 0x01010101u;
        for (int k = 0; k < 8; k++) reinterpret_cast<u32*>(top)[k] = all, reinterpret_cast<u32*>(bottom)[k] = all;
        return;
    }
    s_block[0] = mean;
    if (most < 10) show<true>(top, bottom);  // (the first ten are the corner of 4 x 4)
    else show<false>(top, bottom);
}

void unpack(u32 decoder, u32 y, u32 u, u32 v, u32 width) {
    const auto at = [](u32 a) { return g_base + a; };
    for (u32 i = 0; i < 4; i++)
        if (rd8(decoder + kHasHuffman) >> i & 1) {
            const u32 h = decoder + kHuffman + i * kHuffmanSize;
            prepare(s_huffman[i], at(rd32(h + 0xD8)), at(rd32(h + 0x40)), i & 1);
        }
    Plane planes[3];
    for (u32 i = 0; i < 3; i++) {
        const u32 c = decoder + kComponents + i * kComponentSize, q = decoder + kQuantizers + (rd8(c + 3) & 3) * 256;
        for (u32 k = 0; k < 64; k++) {
            const u32 n = rd32(q + 4 * k);
            float f;
            memcpy(&f, &n, 4);
            s_quantizers[i][(k & 7) << 3 | k >> 3] = f * 0.125f;
        }
        planes[i] = {&s_huffman[(rd8(c + 4) & 1) * 2], &s_huffman[(rd8(c + 5) & 1) * 2 + 1], s_quantizers[i], 0};
    }
    Bits bits{at(rd32(decoder + kBytes)), 0};
    const u32 columns = rd16(decoder + kPerRow), step = rd16(decoder + kLinesPerRow), lines = rd16(decoder + kFirstLine) + rd16(decoder + kScanHeight);
    const u32 interval = rd8(decoder + kRestarts) ? rd16(decoder + kRestartInterval) : 0;
    u32 left = interval;
    u8 *py = at(y), *pu = at(u), *pv = at(v);
    u32 rows = 0;
    for (u32 line = 0; step && line < lines; line += step, rows++) {
        for (u32 x = 0; x < columns; x++) {
            u8* const to = py + x * 64;  // two tiles
            block(bits, planes[0], to, to + width * 4);
            block(bits, planes[0], to + 32, to + 32 + width * 4);
            block(bits, planes[0], to + width * 8, to + width * 12);
            block(bits, planes[0], to + 32 + width * 8, to + 32 + width * 12);
            block(bits, planes[1], pu + x * 32, pu + x * 32 + width * 2);
            block(bits, planes[2], pv + x * 32, pv + x * 32 + width * 2);
            if (interval && !--left) {
                left = interval;
                bits.at = (bits.at + 7) & ~7u;
                for (Plane& p : planes) p.last = 0;
            }
        }
        py += width * 16, pu += width * 4, pv += width * 4;
    }
    _mm_empty();
    memWritten(y, rows * width * 16);
    memWritten(u, rows * width * 4);
    memWritten(v, rows * width * 4);
}

#ifdef R2_THP_CHECK
template <class F>
void check(Ctx& c, u32 width, F orig) {
    static u8* mine = nullptr;
    const u32 decoder = c.r[3], a[3] = {c.r[4], c.r[5], c.r[6]};
    const u32 lines = rd16(decoder + kScanHeight), n[3] = {width * lines, width * lines / 4, width * lines / 4};
    if (!mine) mine = static_cast<u8*>(malloc(640 * 480 * 3 / 2));
    const u64 t0 = __rdtsc();
    unpack(decoder, a[0], a[1], a[2], width);
    const u64 t1 = __rdtsc();
    u8* m = mine;
    for (int i = 0; i < 3; i++) memcpy(m, g_base + a[i], n[i]), m += n[i];
    const u64 t2 = __rdtsc();
    orig();
    const u64 t3 = __rdtsc();
    m = mine;
    u32 off[4] = {};
    for (int i = 0; i < 3; i++)
        for (u32 k = 0; k < n[i]; k++) {
            const int d = abs(int(*m++) - int(g_base[a[i] + k]));
            off[d > 3 ? 3 : d]++;
        }
    static u32 shown = 0;
    if (shown++ < 40 || off[2] || off[3]) logf("thp", "%u x %u: equal %u, off by 1 %u, by 2 %u, more %u; %u against %u thousand cycles", width, lines, off[0], off[1], off[2], off[3], u32((t1 - t0) / 1000), u32((t3 - t2) / 1000));
}
#define UNPACK(name, width) check(c, width, [&] { ORIG(name)(c); })
#else
#define UNPACK(name, width) unpack(c.r[3], c.r[4], c.r[5], c.r[6], width)
#endif

}  // namespace

// (decoder, y, u, v; width)
void hle_ThpUnpack512(Ctx& c) { UNPACK(ThpUnpack512, 512); }
void hle_ThpUnpack640(Ctx& c) { UNPACK(ThpUnpack640, 640); }
void hle_ThpUnpack(Ctx& c) { const u32 width = c.r[7]; UNPACK(ThpUnpack, width); }

}  // namespace rt
