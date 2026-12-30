// MusyX's "high quality" reverb for the original Xbox: ReverbHiChannel (0x8002759C) and
// ReverbHiCrosstalk (0x8002740C), written by hand in PowerPC assembly for the GameCube, a sample at a
// time. Here the stages go over a whole block (160 samples) one after the other, four samples at once
// (in pieces no longer than the stage's delay: it never needs what the piece writes itself).
//
// Per channel: a delay of one sample (see below), three combs side by side, two all-passes, a one-pole low-pass
// and a third all-pass; then the wet signal is mixed with the dry one. The delay lines' samples stay in
// the processor's own byte order: nothing else reads them.
#include <xmmintrin.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "runtime.h"
#include "table.h"

namespace rt {
namespace {

constexpr u32 kN = 160;
struct alignas(16) Block {
    float v[kN];
};

float be(const u8* p) {
    u32 v;
    memcpy(&v, p, 4);
    v = __builtin_bswap32(v);
    float f;
    memcpy(&f, &v, 4);
    return f;
}
u32 be32(const u8* p) {
    u32 v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
void putBe32(u8* p, u32 v) {
    v = __builtin_bswap32(v);
    memcpy(p, &v, 4);
}
void putBe(u8* p, float f) {
    u32 v;
    memcpy(&v, &f, 4);
    putBe32(p, v);
}

// a delay line's descriptor: byte offsets written and read next, length in bytes, the samples, the last one read
enum { kWrite = 0, kRead = 4, kLength = 8, kData = 12, kLast = 16, kLine = 20 };

float constant(u32 at) { return be(g_base + at); }  // of the game's

struct Line {
    float* data;
    u32 length, write, read;  // samples
    // how many samples can go at once: none may be read that this block writes (multiples of four; 0: none)
    u32 step() const {
        const u32 delay = (write + length - read) % length;
        return (delay < kN ? delay : kN) & ~3u;
    }
};
#ifdef R2_REVERB_CHECK
float* g_check[7];
#endif
Line line(const u8* d, int which) {
    float* data = reinterpret_cast<float*>(g_base + be32(d + kData));
#ifdef R2_REVERB_CHECK
    if (g_check[which]) data = g_check[which];
#endif
    return {data, be32(d + kLength) / 4, be32(d + kWrite) / 4, be32(d + kRead) / 4};
}

// out[1..n] = the line's next n samples
void readLine(Line& l, float* out, u32 n) {
    const u32 a = l.length - l.read < n ? l.length - l.read : n;
    memcpy(out, l.data + l.read, 4 * a);
    memcpy(out + a, l.data, 4 * (n - a));
    l.read = l.read + n >= l.length ? l.read + n - l.length : l.read + n;
}
void writeLine(Line& l, const float* in, u32 n) {
    const u32 a = l.length - l.write < n ? l.length - l.write : n;
    memcpy(l.data + l.write, in, 4 * a);
    memcpy(l.data, in + a, 4 * (n - a));
    l.write = l.write + n >= l.length ? l.write + n - l.length : l.write + n;
}
void finish(u8* d, const Line& l, float last) {
    putBe32(d + kWrite, l.write * 4);
    putBe32(d + kRead, l.read * 4);
    putBe(d + kLast, last);
}

struct alignas(16) Delayed {
    float pad[3];
    float v[kN + 1];  // (v[1] is aligned)
};

// v = gain * last + in; line <- v; sum += what the line gives
void comb(u8* d, int which, float gain, const Block& in, Block& sum, bool first) {
    Line l = line(d, which);
    Delayed r;
    Block v;
    float last = be(d + kLast);
    const __m128 g = _mm_set1_ps(gain);
    const u32 step = l.step();
    for (u32 at = 0, n; at < kN; at += n) {
        n = step < kN - at ? step : kN - at;
        r.v[0] = last;
        readLine(l, r.v + 1, n);
        for (u32 i = 0; i < n; i += 4) {
            _mm_store_ps(v.v + i, _mm_add_ps(_mm_mul_ps(g, _mm_loadu_ps(r.v + i)), _mm_load_ps(in.v + at + i)));
            const __m128 o = _mm_load_ps(r.v + 1 + i);
            _mm_store_ps(sum.v + at + i, first ? o : _mm_add_ps(_mm_load_ps(sum.v + at + i), o));
        }
        writeLine(l, v.v, n);
        last = r.v[n];
    }
    finish(d, l, last);
}

// v = gain * last + x; line <- v; x = last - gain * v
void allPass(u8* d, int which, float gain, Block& x) {
    Line l = line(d, which);
    Delayed r;
    Block v;
    float last = be(d + kLast);
    const __m128 g = _mm_set1_ps(gain);
    const u32 step = l.step();
    for (u32 at = 0, n; at < kN; at += n) {
        n = step < kN - at ? step : kN - at;
        r.v[0] = last;
        readLine(l, r.v + 1, n);
        for (u32 i = 0; i < n; i += 4) {
            const __m128 was = _mm_loadu_ps(r.v + i), w = _mm_add_ps(_mm_mul_ps(g, was), _mm_load_ps(x.v + at + i));
            _mm_store_ps(v.v + i, w);
            _mm_store_ps(x.v + at + i, _mm_sub_ps(was, _mm_mul_ps(g, w)));
        }
        writeLine(l, v.v, n);
        last = r.v[n];
    }
    finish(d, l, last);
}

bool silent(const u8* samples) {
    u32 any = 0;
    for (u32 i = 0; i < 4 * kN; i += 4) {
        u32 v;
        memcpy(&v, samples + i, 4);
        any |= v;
    }
    return !any;
}

// samples: 160 big-endian 32-bit ones, in place; s: the reverb's state; false: not one this can do
bool channel(u8* samples, u8* s, u32 ch) {
    u8 *const all = s + 60 * ch, *const combs = s + 0xB4 + 60 * ch;
    for (u32 i = 0; i < 3; i++)
        if (!line(all + kLine * i, int(i)).step() || !line(combs + kLine * i, 3 + int(i)).step()) return false;
    const float a = be(s + 360), damp = be(s + 416), half = constant(0x8009BFD0), mix = be(s + 412) * half;
    const float dry = half - mix, open = constant(0x8009BFD4);
    Block in, x;
    alignas(8) s32 t[2];
    for (u32 i = 0; i < kN; i++) in.v[i] = float(s32(be32(samples + 4 * i)));
    const Block* wetIn = &in;
    Block early;
    if (const u32 n = be32(s + 420); s32(n) != 0) {  // the delay before
        const u32 base = be32(s + 428 + 4 * ch);
        const u32 at = (be32(s + 440 + 4 * ch) - base) / 4;
        float* d = reinterpret_cast<float*>(g_base + base);
#ifdef R2_REVERB_CHECK
        if (g_check[6]) d = g_check[6];
#endif
        // (the game's code keeps the place it has reached in the wrong spot, in the delay's own
        // samples, and starts from the same one every time: it is a delay of one sample)
        early.v[0] = d[at];
        memcpy(early.v + 1, in.v, 4 * (kN - 1));
        d[at] = in.v[kN - 1];
        wetIn = &early;
    }
    for (u32 i = 0; i < 3; i++) comb(combs + kLine * i, 3 + int(i), be(s + 364 + 12 * ch + 4 * i), *wetIn, x, i == 0);
    allPass(all, 0, a, x);
    allPass(all + kLine, 1, a, x);
    float low = be(s + 400 + 4 * ch);
    for (float& f : x.v) f = low = damp * low + f * open;
    putBe(s + 400 + 4 * ch, low);
    allPass(all + 2 * kLine, 2, a, x);
    const __m128 w = _mm_set1_ps(mix), dr = _mm_set1_ps(dry);
    for (u32 i = 0; i < kN; i += 4) {
        const __m128 o = _mm_add_ps(_mm_mul_ps(w, _mm_load_ps(x.v + i)), _mm_mul_ps(dr, _mm_load_ps(in.v + i)));
        for (u32 k = 0; k < 4; k += 2) {
            const __m64 n = _mm_cvttps_pi32(k ? _mm_movehl_ps(o, o) : o);
            memcpy(t, &n, 8);
            putBe32(samples + 4 * (i + k), u32(t[0]));
            putBe32(samples + 4 * (i + k + 1), u32(t[1]));
        }
    }
    _mm_empty();
    return true;
}

}  // namespace

#ifdef R2_REVERB_CHECK
// The game's own code beside this one, on a copy of the state with delay lines of its own
namespace {
struct Shadow {
    u32 of, ch;
    u8 state[452];
    float* lines[7];
};
Shadow s_shadows[16];
int s_shadowCount = 0;
u32 s_checked = 0, s_worst = 0;
}  // namespace
void checkChannel(Ctx& c, u8* samples, u8* s) {
    const u32 ch = c.r[5];
    Shadow* w = nullptr;
    for (int i = 0; i < s_shadowCount; i++)
        if (s_shadows[i].of == c.r[4] && s_shadows[i].ch == ch) w = &s_shadows[i];
    u8* d[6];
    for (int i = 0; i < 6; i++) d[i] = (i < 3 ? s : s + 0xB4) + 60 * ch + kLine * (i % 3);
    const u32 n = be32(s + 420);
    if (w) {  // set up anew: start over
        bool same = !memcmp(w->state + 420, s + 420, 20);
        for (int i = 0; i < 6; i++) {
            const u8* o = w->state + (d[i] - s);
            same &= !memcmp(d[i] + kLength, o + kLength, 8);
            const s32 len = s32(be32(o + kLength)), lag = (s32(be32(d[i] + kWrite) - be32(d[i] + kRead)) + len) % len, own = (s32(be32(o + kWrite) - be32(o + kRead)) + len) % len;
            if (lag != own) logf("reverb", "channel %u line %d: delay %d, was %d", ch, i, lag / 4, own / 4);
            same &= lag == own;
        }
        if (!same) *w = s_shadows[--s_shadowCount], w = nullptr;
    }
    if (!w) {
        if (s_shadowCount == 16) return;
        w = &s_shadows[s_shadowCount++];
        w->of = c.r[4], w->ch = ch;
        memcpy(w->state, s, 452);
        for (int i = 0; i < 6; i++) w->lines[i] = static_cast<float*>(calloc(1, be32(d[i] + kLength)));
        w->lines[6] = n ? static_cast<float*>(calloc(n, 4)) : nullptr;
        logf("reverb", "state %08X channel %u: delay %u, lines %u %u %u %u %u %u; steps %u %u %u %u", c.r[4], ch, n, be32(d[0] + 8) / 4, be32(d[1] + 8) / 4, be32(d[2] + 8) / 4, be32(d[3] + 8) / 4, be32(d[4] + 8) / 4, be32(d[5] + 8) / 4, line(d[0], 0).step(), line(d[1], 1).step(), line(d[2], 2).step(), line(d[3], 3).step());
    }
    // this one on the copy (only the descriptors' data pointers differ: they are put in for the call)
    memcpy(w->state + 360, s + 360, 40);
    memcpy(w->state + 412, s + 412, 12);
    u8 mine[4 * kN], theirs[4 * kN], in[4 * kN];
    memcpy(mine, samples, sizeof mine), memcpy(in, samples, sizeof in);
    for (int i = 0; i < 7; i++) g_check[i] = w->lines[i];
    const bool did = channel(mine, w->state, ch);
    for (float*& p : g_check) p = nullptr;
    const u32 r3 = c.r[3];
    ORIG(ReverbHiChannel)(c);
    memcpy(theirs, g_base + r3, sizeof theirs);
    u32 worst = 0, peak = 0;
    for (u32 i = 0; i < kN; i++) worst = std::max(worst, u32(std::abs(s32(be32(mine + 4 * i)) - s32(be32(theirs + 4 * i))))), peak = std::max(peak, u32(std::abs(s32(be32(theirs + 4 * i)))));
    s_worst = std::max(s_worst, worst);
    static u32 heard = 0, told = 0;
    if (peak && ++heard % 200 == 1) logf("reverb", "block %u channel %u: difference %u of %u", s_checked, ch, worst, peak);
    if (worst > 4 && told++ < 12) {
        u32 i = 0;
        while (std::abs(s32(be32(mine + 4 * i)) - s32(be32(theirs + 4 * i))) <= 4) i++;
        logf("reverb", "block %u channel %u from sample %u: %d, the game's %d; in %d", s_checked, ch, i, s32(be32(mine + 4 * i)), s32(be32(theirs + 4 * i)), s32(be32(in + 4 * i)));
    }
    if (++s_checked % 2000 == 0 || (!did && s_checked < 10)) logf("reverb", "%u blocks: worst difference %u; now %u of %u%s", s_checked, s_worst, worst, peak, did ? "" : " (not done)");
}
#endif

void hle_ReverbHiChannel(Ctx& c) {
    u8 *const samples = g_base + c.r[3], *const s = g_base + c.r[4];
#ifdef R2_REVERB_CHECK
    return checkChannel(c, samples, s);
#endif
    // Nothing in and nothing left to hear for longer than the longest delay (0.2 s): nothing to do.
    // The buses are silent most of the time.
    static struct {
        u32 state = 0, blocks = 0;
    } s_quiet[16];
    auto& q = s_quiet[(c.r[4] >> 5 ^ c.r[5]) & 15];
    if (q.state != c.r[4] + c.r[5]) q = {c.r[4] + c.r[5], 0};
    const bool silentIn = silent(samples);
    if (silentIn && q.blocks >= 40) return;
    if (!channel(samples, s, c.r[5])) return ORIG(ReverbHiChannel)(c);
    q.blocks = silentIn && silent(samples) ? q.blocks + 1 : 0;
}

// left = left * f2 + right * f1; right = (left * f1 + right * f2) * k
void hle_ReverbHiCrosstalk(Ctx& c) {
    u8 *const l = g_base + c.r[3], *const r = g_base + c.r[4];
    if (silent(l) && silent(r)) return;
    const float same = float(c.f[2]), other = float(c.f[1]), k = constant(0x8009BFD0);
    const __m128 ll = _mm_set1_ps(same), lr = _mm_set1_ps(other), rl = _mm_set1_ps(other * k), rr = _mm_set1_ps(same * k);
    alignas(16) float a[4], b[4];
    alignas(8) s32 t[4];
    for (u32 i = 0; i < kN; i += 4) {
        for (u32 j = 0; j < 4; j++) a[j] = float(s32(be32(l + 4 * (i + j)))), b[j] = float(s32(be32(r + 4 * (i + j))));
        const __m128 x = _mm_load_ps(a), y = _mm_load_ps(b);
        const auto put = [&](u8* to, __m128 o) {  // (rounded to the nearest)
            const __m64 lo = _mm_cvtps_pi32(o), hi = _mm_cvtps_pi32(_mm_movehl_ps(o, o));
            memcpy(t, &lo, 8);
            memcpy(t + 2, &hi, 8);
            for (u32 j = 0; j < 4; j++) putBe32(to + 4 * (i + j), u32(t[j]));
        };
        put(l, _mm_add_ps(_mm_mul_ps(x, ll), _mm_mul_ps(y, lr)));
        put(r, _mm_add_ps(_mm_mul_ps(x, rl), _mm_mul_ps(y, rr)));
    }
    _mm_empty();
}

}  // namespace rt
