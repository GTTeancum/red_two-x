// MusyX's DSP program for the original Xbox: what hw/musyx_dsp.cpp does (read that first: the
// command list, the voices' parameter blocks, the buses), for the game's own stereo output only
// and in a form a Pentium III gets through quickly. Two hundred lists a second, some forty voices
// each, up to nine buses a voice: samples are decoded a run at a time, and resampled and mixed
// with MMX. Volumes lose their lowest bit there, and a voice louder than 16 bits is clipped.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <xmmintrin.h>

#include "hw/musyx_dsp.h"
#include "runtime.h"

namespace rt {
namespace {

constexpr int kN = 160;   // samples a list (5 ms at 32 kHz)
constexpr int kSub = 32;  // samples a subframe
constexpr u32 kAramMask = 0x00FFFFFF;

// PB word indices (voice.h, MusyX <= 2.0.0)
enum : int {
    PB_SRC_SELECT = 4, PB_MIXER_CTRL = 6, PB_STATE = 7, PB_LOOP_TYPE = 8,
    PB_VL = 9, PB_VR = 11, PB_VAL = 13, PB_VAR = 15, PB_VBL = 17, PB_VBR = 19, PB_VBS = 21, PB_VS = 23, PB_VAS = 25,
    PB_UPD_NUM = 34, PB_UPD_HI = 39, PB_UPD_LO = 40,
    PB_DPOP_L = 41, PB_DPOP_AL = 42, PB_DPOP_BL = 43, PB_DPOP_R = 44, PB_DPOP_AR = 45, PB_DPOP_BR = 46,
    PB_DPOP_S = 47, PB_DPOP_AS = 48, PB_DPOP_BS = 49,
    PB_VE_VOL = 50, PB_VE_DELTA = 51,
    PB_LOOP_FLAG = 55, PB_FORMAT = 56, PB_LOOP_HI = 57, PB_LOOP_LO = 58, PB_END_HI = 59, PB_END_LO = 60,
    PB_CUR_HI = 61, PB_CUR_LO = 62, PB_COEFS = 63, PB_GAIN = 79, PB_PS = 80, PB_YN1 = 81, PB_YN2 = 82,
    PB_RATIO_HI = 83, PB_RATIO_LO = 84, PB_FRAC = 85, PB_LAST = 86,
    PB_LOOP_PS = 90, PB_LOOP_YN1 = 91, PB_LOOP_YN2 = 92, PB_STREAM_LOOPS = 93,
    PB_WORDS = 94,
};

enum { L = 0, R = 1, S = 2 };
alignas(16) s32 s_main[3][kN], s_auxA[3][kN], s_auxB[3][kN];
alignas(16) s32 s_out[3][kN];
alignas(16) s16 s_poly[128][4];
// What the voices of a list add up to, by bus, in halves; into the buses above when all are through
alignas(16) s16 s_sum[9][kN];
u16 s_mixes[9];  // each has lost half of the last place on average
bool s_silent[9];  // (wake)
u32 s_loudest = 0, s_drowned = 0;  // the volume of this list's loudest voice; what nobody hears beside the last one's
u64 s_lists = 0, s_voices = 0;

u8* mem(u32 a, u32 len) { return physPtr(a & 0x01FFFFFF, len); }
inline u16 be16(const u8* p) { return u16(p[0] << 8 | p[1]); }
inline u32 be32(const u8* p) {
    u32 v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
inline void put32(u8* p, u32 v) {
    v = __builtin_bswap32(v);
    memcpy(p, &v, 4);
}
inline s32 clamp16(s32 v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }
inline u8 aramByte(u32 x) { return aramPiece(x & kAramMask)[x & 0xFFFF]; }

void initPolyphase() {  // (as in hw/musyx_dsp.cpp)
    constexpr double kPi = 3.14159265358979323846;
    for (int p = 0; p < 128; p++) {
        const double f = p / 128.0;
        double w[4], sum = 0;
        for (int k = 0; k < 4; k++) {
            const double x = (k - 1) - f;
            const double sinc = std::fabs(x) < 1e-9 ? 1.0 : std::sin(kPi * x) / (kPi * x);
            const double win = std::fabs(x) < 2 ? std::cos(kPi * x / 4.0) : 0.0;
            w[k] = sinc * win;
            sum += w[k];
        }
        int acc = 0;
        for (int k = 0; k < 3; k++) {
            s_poly[p][k] = s16(std::lround(w[k] / sum * 32767.0));
            acc += s_poly[p][k];
        }
        s_poly[p][3] = s16(32767 - acc);
    }
}

// n (at most 14) samples of one ADPCM frame, from nibble `first` of p on: nibble * 2^shift + the last two
// samples by their coefficients, in 1/2048. The state (last, the one before) is kept in y
inline void adpcm(s16* out, const u8* p, u32 first, u32 n, u32 shift, const u16* coefs, u16* y) {
    alignas(8) s32 nib[16];
    const s32 half[2] = {1024, 1024};
    u32 bytes[3];
    memcpy(bytes, p, (first + n + 1) >> 1);
    const u32 pairs = (first + n + 3) >> 2;  // (two bytes, four nibbles, at a time)
    __asm__("movd %[sh], %%mm7\n\t"
            "movq %[half], %%mm6\n\t"
            "xor %%ecx, %%ecx\n"
            "1:\n\t"
            "movd (%[b],%%ecx), %%mm0\n\t"
            "punpcklbw %%mm0, %%mm0\n\t"  // each byte twice
            "movq %%mm0, %%mm1\n\t"
            "psraw $12, %%mm0\n\t"  // its upper nibble
            "psllw $4, %%mm1\n\t"
            "psraw $12, %%mm1\n\t"  // and the lower
            "punpcklwd %%mm1, %%mm0\n\t"
            "movq %%mm0, %%mm2\n\t"
            "punpcklwd %%mm0, %%mm0\n\t"
            "punpckhwd %%mm2, %%mm2\n\t"
            "psrad $16, %%mm0\n\t"
            "psrad $16, %%mm2\n\t"
            "pslld %%mm7, %%mm0\n\t"
            "pslld %%mm7, %%mm2\n\t"
            "paddd %%mm6, %%mm0\n\t"
            "paddd %%mm6, %%mm2\n\t"
            "movq %%mm0, (%[n],%%ecx,8)\n\t"
            "movq %%mm2, 8(%[n],%%ecx,8)\n\t"
            "add $2, %%ecx\n\t"
            "cmp %[pairs], %%ecx\n\t"
            "jb 1b"
            :
            : [b] "r"(bytes), [n] "r"(nib), [sh] "m"(shift), [half] "m"(half), [pairs] "r"(2 * pairs)
            : "ecx", "mm0", "mm1", "mm2", "mm6", "mm7", "memory", "cc");
    intptr_t i = -intptr_t(n);
    u32 v;
    __asm__("movd %[y], %%mm0\n\t"
            "movd %[c], %%mm7\n"
            "1:\n\t"
            "movq %%mm0, %%mm1\n\t"
            "pmaddwd %%mm7, %%mm0\n\t"
            "paddd (%[n],%[i],4), %%mm0\n\t"
            "psrad $11, %%mm0\n\t"
            "packssdw %%mm0, %%mm0\n\t"
            "punpcklwd %%mm1, %%mm0\n\t"
            "movd %%mm0, %[v]\n\t"
            "movw %w[v], (%[o],%[i],2)\n\t"
            "inc %[i]\n\t"
            "jnz 1b"
            : [i] "+r"(i), [v] "=&r"(v)
            : [n] "r"(nib + first + n), [o] "r"(out + n), [y] "m"(*reinterpret_cast<const u32*>(y)), [c] "m"(*reinterpret_cast<const u32*>(coefs))
            : "mm0", "mm1", "mm7", "memory", "cc");
    memcpy(y, &v, 4);
}

// The next n samples of a voice from ARAM, advancing (and looping) its address. Without out they are only passed
void decode(u16* w, s16* out, u32 n) {
    u32 a = u32(w[PB_CUR_HI]) << 16 | w[PB_CUR_LO];
    const u32 end = u32(w[PB_END_HI]) << 16 | w[PB_END_LO];
    const u16 format = w[PB_FORMAT];
    while (n) {
        u32 k = n;  // samples in one go: none past the end address or the end of what lies together
        u32 last;   // the address of the last one
        if (format == 0) {  // ADPCM: nibble addresses, 8-byte frames (a header byte, 14 nibbles)
            if (!(a & 15)) {
                w[PB_PS] = aramByte(a >> 1);
                a += 2;
            }
            k = std::min(k, 16 - (a & 15));
            if (end >= a) k = std::min(k, end - a + 1);
            const u32 ps = w[PB_PS], ci = (ps >> 4) & 7;
            if (out) adpcm(out, &aramPiece((a >> 1) & kAramMask)[(a >> 1) & 0xFFFF], a & 1, k, 11 + (ps & 15), &w[PB_COEFS + ci * 2], &w[PB_YN1]), out += k;
        } else if (format == 0x0A || format == 0x19) {  // PCM: sample addresses
            const u32 shift = format == 0x0A;
            const s32 gain = w[PB_GAIN];
            const u32 at = (a << shift) & kAramMask;
            k = std::min(k, (0x10000 - (at & 0xFFFF)) >> shift);
            if (end >= a) k = std::min(k, end - a + 1);
            const u8* p = &aramPiece(at)[at & 0xFFFF];
            if (!out) {
            } else if (shift)
                for (u32 i = 0; i < k; i++, p += 2) *out++ = s16(clamp16((s32(s16(be16(p))) * gain) >> 11));
            else
                for (u32 i = 0; i < k; i++) *out++ = s16(clamp16(s32(s8(p[i])) * gain));
        } else {
            if (end >= a) k = std::min(k, end - a + 1);
            if (out) memset(out, 0, 2 * k), out += k;
        }
        last = a + k - 1;
        n -= k;
        if (last != end) {
            a = last + 1;
            continue;
        }
        a = u32(w[PB_LOOP_HI]) << 16 | w[PB_LOOP_LO];
        if (format == 0) {
            if (w[PB_LOOP_FLAG]) {
                w[PB_PS] = w[PB_LOOP_PS];
                if (w[PB_LOOP_TYPE] == 0) w[PB_YN1] = w[PB_LOOP_YN1], w[PB_YN2] = w[PB_LOOP_YN2];
            } else {  // one-shot: on into ARAM's zero buffer
                w[PB_PS] = 0;
                w[PB_YN1] = w[PB_YN2] = 0;
            }
        }
        if (w[PB_LOOP_FLAG]) w[PB_STREAM_LOOPS]++;
    }
    w[PB_CUR_HI] = u16(a >> 16), w[PB_CUR_LO] = u16(a);
}

// count (at most 160) resampled samples
void resample(u16* w, s16* out, int count) {
    const u32 sel = w[PB_SRC_SELECT];
    const u32 ratio = sel == 2 ? 0x10000 : u32(w[PB_RATIO_HI]) << 16 | w[PB_RATIO_LO];
    alignas(8) s16 h[4 + 260];  // the last four samples, then the new ones
    memcpy(h, &w[PB_LAST], 8);
    u32 frac = w[PB_FRAC];
    for (int left = count; left;) {
        // as many as the buffer has room for
        const int k = ratio <= 0x18000 ? left : std::min(left, std::max(1, int(0xFF0000 / ratio)));
        u32 need = u32((u64(frac) + u64(ratio) * u32(k)) >> 16);
        while (need > 256) {  // (a voice at more than 256 times its speed: only its last samples count)
            decode(w, h + 4, 256);
            memcpy(h, h + 256, 8);
            need -= 256;
            frac -= 256 << 16;
        }
        decode(w, h + 4, need);
        u32 at = frac;
        if (sel == 0) {
            // (two at a time)
            int i = 0;
            for (; i + 1 < k; i += 2, out += 2) {
                const u32 at1 = at + ratio;
                at = at1 + ratio;
                __asm__("movq %[a], %%mm0\n\t"
                        "movq %[b], %%mm1\n\t"
                        "pmaddwd %[pa], %%mm0\n\t"
                        "pmaddwd %[pb], %%mm1\n\t"
                        "movq %%mm0, %%mm2\n\t"
                        "punpckldq %%mm1, %%mm0\n\t"
                        "punpckhdq %%mm1, %%mm2\n\t"
                        "paddd %%mm2, %%mm0\n\t"
                        "psrad $15, %%mm0\n\t"
                        "packssdw %%mm0, %%mm0\n\t"
                        "movd %%mm0, %[o]"
                        : [o] "=m"(*reinterpret_cast<u32*>(out))
                        : [a] "m"(*reinterpret_cast<const s16(*)[4]>(h + (at1 >> 16))), [pa] "m"(s_poly[(at1 & 0xFFFF) >> 9]),
                          [b] "m"(*reinterpret_cast<const s16(*)[4]>(h + (at >> 16))), [pb] "m"(s_poly[(at & 0xFFFF) >> 9])
                        : "mm0", "mm1", "mm2");
            }
            for (; i < k; i++) {
                at += ratio;
                const s16 *x = h + (at >> 16), *c = s_poly[(at & 0xFFFF) >> 9];
                *out++ = s16(clamp16((x[0] * c[0] + x[1] * c[1] + x[2] * c[2] + x[3] * c[3]) >> 15));
            }
        } else if (sel == 1) {
            for (int i = 0; i < k; i++) {
                at += ratio;
                const s16* s = h + (at >> 16);
                *out++ = s16(s[1] + (((s[2] - s[1]) * s32((at & 0xFFFF) >> 1)) >> 15));
            }
        } else {
            for (int i = 0; i < k; i++) {
                at += ratio;
                *out++ = h[(at >> 16) + 3];
            }
        }
        memmove(h, h + need, 8);
        frac = at & 0xFFFF;
        left -= k;
    }
    w[PB_FRAC] = u16(frac);
    memcpy(&w[PB_LAST], h, 8);
}

// The same number of samples passed by without being heard: the last few are decoded all the same, so that
// the voice is (nearly) where it should be when it comes back
void pass(u16* w, u32 count) {
    const u32 sel = w[PB_SRC_SELECT];
    const u64 to = u64(w[PB_FRAC]) + u64(sel == 2 ? 0x10000 : u32(w[PB_RATIO_HI]) << 16 | w[PB_RATIO_LO]) * count;
    u32 need = u32(to >> 16);
    w[PB_FRAC] = u16(to);
    constexpr u32 kLast = 32;
    if (need > kLast) decode(w, nullptr, need - kLast), need = kLast;
    s16 h[4 + kLast];
    memcpy(h, &w[PB_LAST], 8);
    decode(w, h + 4, need);
    memcpy(&w[PB_LAST], h + need, 8);
}

// d[i] += smp[i] * volume >> 15 for n samples (a multiple of 8), the volume changing by md a sample; its end value
u16 mix(s32* d, const s16* smp, s32 mv, s32 md, int n) {
    const s32 to = mv + md * n;
    if (to < 0 || to > 0xFFFF) {  // it runs into a limit on the way
        for (int i = 0; i < n; i++) {
            d[i] += (smp[i] * mv) >> 15;
            mv = std::clamp(mv + md, 0, 0xFFFF);
        }
        return u16(mv);
    }
    alignas(8) s16 v[4] = {s16(mv >> 1), s16((mv + md) >> 1), s16((mv + 2 * md) >> 1), s16((mv + 3 * md) >> 1)};
    alignas(8) s16 dv[4] = {s16(2 * md), s16(2 * md), s16(2 * md), s16(2 * md)};
    intptr_t i = -n;
    __asm__("movq %[v], %%mm6\n\t"
            "movq %[dv], %%mm7\n"
            "1:\n\t"
            "movq (%[s],%[i],2), %%mm0\n\t"
            "movq %%mm0, %%mm1\n\t"
            "pmullw %%mm6, %%mm0\n\t"
            "pmulhw %%mm6, %%mm1\n\t"
            "movq %%mm0, %%mm2\n\t"
            "punpcklwd %%mm1, %%mm0\n\t"
            "punpckhwd %%mm1, %%mm2\n\t"
            "psrad $14, %%mm0\n\t"
            "psrad $14, %%mm2\n\t"
            "paddd (%[d],%[i],4), %%mm0\n\t"
            "paddd 8(%[d],%[i],4), %%mm2\n\t"
            "paddw %%mm7, %%mm6\n\t"
            "movq %%mm0, (%[d],%[i],4)\n\t"
            "movq %%mm2, 8(%[d],%[i],4)\n\t"
            "add $4, %[i]\n\t"
            "jnz 1b"
            : [i] "+r"(i)
            : [d] "r"(d + n), [s] "r"(smp + n), [v] "m"(v), [dv] "m"(dv)
            : "mm0", "mm1", "mm2", "mm6", "mm7", "memory");
    return u16(to);
}

// The same into the sums of halves, for a volume that stays below 0x8000
u16 mixHalf(s16* d, const s16* smp, s32 mv, s32 md, int n) {
    alignas(8) s16 v[4] = {s16(mv), s16(mv + md), s16(mv + 2 * md), s16(mv + 3 * md)};
    alignas(8) s16 dv[4] = {s16(4 * md), s16(4 * md), s16(4 * md), s16(4 * md)};
    intptr_t i = -2 * n;
    __asm__("movq %[v], %%mm6\n\t"
            "movq %[dv], %%mm7\n"
            "1:\n\t"
            "movq (%[s],%[i]), %%mm0\n\t"
            "movq 8(%[s],%[i]), %%mm1\n\t"
            "pmulhw %%mm6, %%mm0\n\t"
            "paddw %%mm7, %%mm6\n\t"
            "pmulhw %%mm6, %%mm1\n\t"
            "paddw %%mm7, %%mm6\n\t"
            "paddsw (%[d],%[i]), %%mm0\n\t"
            "paddsw 8(%[d],%[i]), %%mm1\n\t"
            "movq %%mm0, (%[d],%[i])\n\t"
            "movq %%mm1, 8(%[d],%[i])\n\t"
            "add $16, %[i]\n\t"
            "jnz 1b"
            : [i] "+r"(i)
            : [d] "r"(d + n), [s] "r"(smp + n), [v] "m"(v), [dv] "m"(dv)
            : "mm0", "mm1", "mm6", "mm7", "memory");
    return u16(mv + md * n);
}

// The voice's envelope over n samples; its end value
u16 envelope(s16* smp, s32 vol, s32 change, int n) {
    const s32 to = vol + change * n;
    if (to < 0 || to > 0xFFFF) {  // it runs into a limit on the way
        for (int i = 0; i < n; i++) {
            smp[i] = s16(clamp16((smp[i] * vol) >> 15));
            vol = std::clamp(vol + change, 0, 0xFFFF);
        }
        return u16(vol);
    }
    alignas(8) s16 v[4] = {s16(vol >> 1), s16((vol + change) >> 1), s16((vol + 2 * change) >> 1), s16((vol + 3 * change) >> 1)};
    alignas(8) s16 dv[4] = {s16(2 * change), s16(2 * change), s16(2 * change), s16(2 * change)};
    intptr_t i = -n;
    __asm__("movq %[v], %%mm6\n\t"
            "movq %[dv], %%mm7\n"
            "1:\n\t"
            "movq (%[s],%[i],2), %%mm0\n\t"
            "movq %%mm0, %%mm1\n\t"
            "pmullw %%mm6, %%mm0\n\t"
            "pmulhw %%mm6, %%mm1\n\t"
            "movq %%mm0, %%mm2\n\t"
            "punpcklwd %%mm1, %%mm0\n\t"
            "punpckhwd %%mm1, %%mm2\n\t"
            "psrad $14, %%mm0\n\t"
            "psrad $14, %%mm2\n\t"
            "paddw %%mm7, %%mm6\n\t"
            "packssdw %%mm2, %%mm0\n\t"
            "movq %%mm0, (%[s],%[i],2)\n\t"
            "add $4, %[i]\n\t"
            "jnz 1b"
            : [i] "+r"(i)
            : [s] "r"(smp + n), [v] "m"(v), [dv] "m"(dv)
            : "mm0", "mm1", "mm2", "mm6", "mm7", "memory");
    return u16(to);
}

void wake(u32 first, u32 n);
void processVoice(u32 pbAddr) {
    u8* const p = mem(pbAddr, PB_WORDS * 2);
    if (!p) return;
    alignas(4) u16 w[PB_WORDS];
    const auto swapped = [](void* to, const void* from) {
        const u32* a = static_cast<const u32*>(from);
        u32* b = static_cast<u32*>(to);
        for (int i = 0; i < PB_WORDS / 2; i++) b[i] = ((a[i] & 0x00FF00FF) << 8) | ((a[i] >> 8) & 0x00FF00FF);
    };
    swapped(w, p);
    s_voices++;

    // the buses this voice feeds
    const u32 mc = w[PB_MIXER_CTRL];
    const bool useS = mc & 4, useA = mc & 1, useB = mc & 0x12;
    static const struct {
        u8 vol, dpop;  // (the volume's change a sample lies after it)
        s32* dst;
    } bus[9] = {
        {PB_VL, PB_DPOP_L, s_main[L]},   {PB_VR, PB_DPOP_R, s_main[R]},   {PB_VS, PB_DPOP_S, s_main[S]},
        {PB_VAL, PB_DPOP_AL, s_auxA[L]}, {PB_VAR, PB_DPOP_AR, s_auxA[R]}, {PB_VAS, PB_DPOP_AS, s_auxA[S]},
        {PB_VBL, PB_DPOP_BL, s_auxB[L]}, {PB_VBR, PB_DPOP_BR, s_auxB[R]}, {PB_VBS, PB_DPOP_BS, s_auxB[S]},
    };
    const bool enabled[9] = {true, true, useS, useA, useA, useA && (mc & 0x14), useB, useB, useB && useS};

    u32 upd = u32(w[PB_UPD_HI]) << 16 | w[PB_UPD_LO];
    s32 last = 0;
    for (int sf = 0, run; sf < 5; sf += run) {
        for (u32 n = w[PB_UPD_NUM + sf]; n; n--) {  // parameter changes for this subframe
            const u8* e = mem(upd, 4);
            upd += 4;
            if (!e) break;
            if (const u32 off = be16(e); off < PB_WORDS) w[off] = be16(e + 2);
        }
        // up to the next changes in one go
        for (run = 1; sf + run < 5 && !w[PB_UPD_NUM + sf + run];) run++;
        if (w[PB_STATE] != 1) continue;
        const int n = run * kSub;
        s32 vol = w[PB_VE_VOL];  // (0x8000: as it is)
        const s32 change = s16(w[PB_VE_DELTA]);
        u32 top = 0;
        for (int b = 0; b < 9; b++)
            if (enabled[b] && (w[bus[b].vol] || w[bus[b].vol + 1])) top = std::max({top, u32(w[bus[b].vol]), u32(std::clamp(w[bus[b].vol] + s16(w[bus[b].vol + 1]) * n, 0, 0xFFFF))});
        top = u32(u64(top) * u32(std::max(vol, std::clamp(vol + change * n, 0, 0xFFFF))) >> 15);
        s_loudest = std::max(s_loudest, top);
        if (top <= s_drowned) {  // (more than half of them, in flight)
            pass(w, n);
            w[PB_VE_VOL] = u16(std::clamp(vol + change * n, 0, 0xFFFF));
            for (int b = 0; b < 9; b++)
                if (enabled[b]) w[bus[b].vol] = u16(std::clamp(w[bus[b].vol] + s16(w[bus[b].vol + 1]) * n, 0, 0xFFFF));
            last = 0;
            continue;
        }
        alignas(8) s16 smp[kN];
        resample(w, smp, n);
        if (vol != 0x8000 || change) vol = envelope(smp, vol, change, n);
        w[PB_VE_VOL] = u16(vol);
        last = smp[n - 1];
        for (int b = 0; b < 9; b++) {
            const s32 mv = w[bus[b].vol], md = s16(w[bus[b].vol + 1]);
            if (!enabled[b] || !(mv || md)) continue;
            const s32 to = mv + md * n;
            if (mv < 0x8000 && to >= 0 && to < 0x8000) w[bus[b].vol] = mixHalf(s_sum[b] + sf * kSub, smp, mv, md, n), s_mixes[b] += sf == 0;
            else wake(b, 1), w[bus[b].vol] = mix(bus[b].dst + sf * kSub, smp, mv, md, n);
        }
    }
    // what each bus last received from this voice (the CPU fades it out when it stops)
    for (int b = 0; b < 9; b++) w[bus[b].dpop] = u16(enabled[b] ? clamp16((last * s32(w[bus[b].vol])) >> 15) : 0);
    swapped(p, w);
}

// --- buffers in main memory: big-endian s32 -------------------------------------------------------
void upload(u32 addr, const s32* src, u32 n) {
    u8* p = mem(addr, n * 4);
    if (!p) return;
    for (u32 i = 0; i < n; i += 8) {  // (n: always a multiple of it)
        _mm_prefetch(reinterpret_cast<const char*>(p + 4 * i + 128), _MM_HINT_T0);
        for (u32 k = i; k < i + 8; k++) put32(p + 4 * k, u32(src[k]));
    }
}
void addLRS(u32 addr, s32 (*dst)[kN]) {
    const u8* p = mem(addr, 3 * kN * 4);
    if (!p) return;
    s32* d = dst[0];
    for (int i = 0; i < 3 * kN; i += 8) {
        _mm_prefetch(reinterpret_cast<const char*>(p + 4 * i + 128), _MM_HINT_NTA);
        for (int k = i; k < i + 8; k++) d[k] += s32(be32(p + 4 * k));
    }
}

// The buses, and whether one is silent so far: then there is nothing yet where it lies
s32* const s_bus[9] = {s_main[L], s_main[R], s_main[S], s_auxA[L], s_auxA[R], s_auxA[S], s_auxB[L], s_auxB[R], s_auxB[S]};
void wake(u32 first, u32 n) {
    for (u32 b = first; b < first + n; b++)
        if (s_silent[b]) s_silent[b] = false, memset(s_bus[b], 0, 4 * kN);
}
void uploadBuses(u32 addr, u32 first, u32 n) {
    for (u32 b = first; b < first + n; b++, addr += 4 * kN) {
        if (!s_silent[b]) upload(addr, s_bus[b], kN);
        else if (u8* p = mem(addr, 4 * kN)) memset(p, 0, 4 * kN);
    }
}

void runList(u32 addr) {
    s_lists++;
    for (int guard = 0; guard < 100000; guard++) {
        const u8* p = mem(addr, 16);
        if (!p) return;
        const u32 cmd = be16(p);
        const auto arg = [&](int i) { return be16(p + 2 + 2 * i); };
        const auto arg32 = [&](int i) { return u32(arg(i)) << 16 | arg(i + 1); };
        switch (cmd) {
        case 0: {  // SETUP: the studio's buses start from its depop ramps
            const u8* spb = mem(arg32(0), 0x36);
            for (int b = 0; b < 9; b++) {
                s32 start = spb ? s32(be32(spb + b * 6)) : 0;
                const s32 delta = spb ? s16(be16(spb + b * 6 + 4)) : 0;
                s_silent[b] = !start && !delta;
                if (!s_silent[b])
                    for (int i = 0; i < kN; i++, start += delta) s_bus[b][i] = start;
            }
            addr += 2 * 3;
            break;
        }
        case 1: {  // DL_AND_VOL_MIX: another studio's output into main / aux A / aux B
            const u8* src = mem(arg32(0), 3 * kN * 4);
            s32* const dst[3] = {s_main[0], s_auxA[0], s_auxB[0]};
            wake(0, 9);
            for (int k = 0; k < 3 && src; k++) {
                const s32 vol = arg(2 + k);
                if (vol == 0x8000)
                    for (int i = 0; i < 3 * kN; i++) dst[k][i] += s32(be32(src + 4 * i));
                else if (vol)
                    for (int i = 0; i < 3 * kN; i++) dst[k][i] += s32((s64(s32(be32(src + 4 * i))) * vol) >> 15);
            }
            addr += 2 * 6;
            break;
        }
        case 2: {  // PB_ADDR + PROCESS: the voice list
            u32 pb = arg32(0);
            addr += 2 * 3;
            const u8* q = mem(addr, 2);
            if (q && be16(q) == 3) addr += 2;
            memset(s_sum, 0, sizeof s_sum);
            memset(s_mixes, 0, sizeof s_mixes);
            s_drowned = s_loudest >> 5, s_loudest = 0;  // (30 dB below)
            for (int n = 0; pb && n < 256; n++) {
                const u8* h = mem(pb, 4);
                if (!h) break;
                const u32 next = be32(h);
                if (next)
                    for (u32 i = 0; i < PB_WORDS * 2; i += 32) _mm_prefetch(reinterpret_cast<const char*>(mem(next, 4) + i), _MM_HINT_T0);
                processVoice(pb);
                pb = next;
            }
            __asm__ volatile("emms");
            for (int b = 0; b < 9; b++) {
                if (!s_mixes[b]) continue;
                s32* const to = s_bus[b];
                const s16* const from = s_sum[b];
                const s32 more = s_mixes[b];
                if (s_silent[b])
                    for (int i = 0; i < kN; i++) to[i] = 2 * from[i] + more;
                else
                    for (int i = 0; i < kN; i++) to[i] += 2 * from[i] + more;
                s_silent[b] = false;
            }
            break;
        }
        case 3:  // PROCESS without PB_ADDR: nothing to do
            addr += 2;
            break;
        case 4:  // MIX_AUXA: aux A out to the CPU's effect, its processed return into main
        case 5:  // MIX_AUXB
            uploadBuses(arg32(0), cmd == 4 ? 3 : 6, 3);
            wake(0, 3);
            addLRS(arg32(2), s_main);
            addr += 2 * 5;
            break;
        case 16:  // MIX_AUXB_LR (DPL2 studios): the rear, aux B L/R, goes up, and what went up the
                  // list before comes back encoded into main L/R (rear right inverted)
            uploadBuses(arg32(0), 6, 2);
            wake(0, 2);
            if (const u8* q = mem(arg32(2), 2 * kN * 4))
                for (int i = 0; i < kN; i++) {
                    s_main[L][i] += s32(be32(q + 4 * i));
                    s_main[R][i] -= s32(be32(q + 4 * (kN + i)));
                }
            addr += 2 * 5;
            break;
        case 6:  // UPLOAD_LRS: the studio's main buses to main memory
            uploadBuses(arg32(0), 0, 3);
            addr += 2 * 3;
            break;
        case 17: {  // SET_OPPOSITE_LR: the final mix starts with the last surround folded in
            const u8* q = mem(arg32(0), kN * 4);
            for (int i = 0; i < kN; i++) {
                const s32 x = q ? s32(be32(q + i * 4)) : 0;
                s_out[L][i] = -x;
                s_out[R][i] = x;
                s_out[S][i] = 0;
            }
            addr += 2 * 3;
            break;
        }
        case 9:  // MIX_AUXB_NOWRITE: a master studio's uploaded output into the final mix
            addLRS(arg32(0), s_out);
            addr += 2 * 3;
            break;
        case 14:  // OUTPUT: S up for the next list's fold, 16-bit stereo to the AI buffer
            upload(arg32(0), s_out[S], kN);
            if (u8* d = mem(arg32(2), kN * 4))
                for (int i = 0; i < kN; i++) put32(d + 4 * i, u32(clamp16(s_out[L][i])) << 16 | u16(clamp16(s_out[R][i])));
            addr += 2 * 5;
            break;
        case 13:  // MORE: the list continues at another address
            addr = arg32(0);
            break;
        case 15: return;  // END
        case 18:          // compressor (MusyX >= 2.0.1)
            addr += 2 * 5;
            break;
        default: {
            static int warned = 0;
            if (warned++ < 8) logf("dsp", "MusyX: unknown command %u at %08X", cmd, addr);
            return;
        }
        }
    }
}

bool s_expectList = false;

}  // namespace

bool musyxDspMail(u32 mail, u32& reply) {
    static bool init = false;
    if (!init) init = true, initPolyphase();
    if (s_expectList) {
        s_expectList = false;
        runList(mail);
        reply = 0xDCD10001;  // done: the task manager calls MusyX's resume callback
        return true;
    }
    if ((mail >> 16) == 0xBABE) s_expectList = true;
    return false;
}

const s16* musyxDiscreteBlock(const u8*, u32) { return nullptr; }

std::string musyxDspStats() {
    char b[96];
    snprintf(b, sizeof b, "%u lists, %u voice frames", u32(s_lists), u32(s_voices));
    s_lists = s_voices = 0;
    return b;
}

}  // namespace rt
