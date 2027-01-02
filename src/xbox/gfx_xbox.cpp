// The game's GX command stream drawn by the original Xbox's GPU (NV2A).
//
// gx_fifo.cpp hands over the stream in runs of complete commands. This file keeps the registers
// they set, notes what changed, and at a draw turns the changed parts into NV2A state: vertex
// programs for the transform unit (nv2a_vp.cpp), register combiners for the TEV (nv2a_rc.cpp),
// textures (nv2a_tex.cpp). Vertices go from the stream or the game's arrays into the push
// buffer, byte-swapped and packed, and the GPU transforms them. Draws that follow each other
// without a change in between become one batch.
//
// Frames: the game draws into the EFB and copies it to the frame buffer the TV shows, often in
// two passes (top and bottom half) with the scissor box offset moving the picture. Here
// everything is drawn at its place on the screen straight into the back buffer: a copy to the
// screen costs nothing, and the last one of a frame flips the buffers.
#include <hal/video.h>
#include <xboxkrnl/xboxkrnl.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include "hw/gx_fifo.h"
#include "nv2a_kit.h"
#include "nv2a_rc.h"
#include "nv2a_tex.h"
#include "ground_xbox.h"
#include "mesh_xbox.h"
#include "x86_emit.h"
#include "nv2a_vp.h"
#include "platform_xbox.h"
#include "runtime.h"
#include "simd_xbox.h"
#include "settings.h"

extern "C" {
#include <pbkit/nv_regs.h>
}

namespace rt::xbox {
bool g_traceFrame = false;
void screenLog(bool on);
}
namespace rt::input {
void poll();
}

extern "C" void r2gpu_print(const char* fmt, ...) {  // pbkit's messages
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt::logf("gpu", "%s", buf);
}

namespace rt {
double frameRateHz() { return 60000.0 / 1001.0; }
static bool s_skipDraws = false;  // a scene skipped at full speed: nothing is drawn
void presentPaced(bool on) { s_skipDraws = !on; }
bool viLocateCopy(u32 dest, u32 strideBytes, u32& line, u32& lines);  // hw.cpp

namespace pacing {
// The game's retraces come with the TV's. (From one retrace's late arrival to the next they came 55 times a second:
// the timer behind them looks once a millisecond.) They stay at least half a period apart.
u64 nextRetrace(u64 now, double hz) {
    const u64 period = u64(double(kTbClock) / hz);
    if (hz > 61. || !r2gpu_vblankTsc) return now + period;
    const u64 since = __builtin_ia32_rdtsc() - r2gpu_vblankTsc;
    if (since > 73333333u) return now + period;  // (no blanks: the picture is off)
    u64 next = now - u64(u32(since)) * (kTbClock / 1000) / 733333u;
    while (next < now + period / 2) next += period;
    return next;
}
double frameStep(double real, double) { return real; }
std::string perfText() { return ""; }
}  // namespace pacing

namespace gfx {
using namespace nv;
namespace {

// --- the registers -----------------------------------------------------------------------------
u32 s_bp[256];
u32 s_bpMask = 0xFFFFFF;
u32 s_bpLast[256];       // the last whole write of a register: the same again does nothing
u32 s_cp[256];
u32 s_tevReg[4][2], s_konst[4][2];  // BP 0xE0..0xE7: registers and constants (bit 23)
union Word {
    u32 u;
    float f;
};
Word s_xf[0x680];        // matrices, normal matrices, post matrices, lights
Word s_xr[0x60];         // XF registers 0x1000..
GxSizer s_sizer;

// what changed since the last draw
enum : u32 {
    kDProj = 1 << 0,     // projection or viewport
    kDVp = 1 << 1,       // what selects the vertex program
    kDFormat = 1 << 2,   // the vertex format
    kDChan = 1 << 3,     // channel colors
    kDLight = 1 << 4,    // lights
    kDTev = 1 << 5,      // what selects the combiners
    kDTevConst = 1 << 6, // TEV registers and constants
    kDTex = 1 << 7,      // textures
    kDPixel = 1 << 8,    // blending, depth, alpha test, culling
    kDScissor = 1 << 9,
    kDFog = 1 << 10,
    kDMisc = 1 << 11,    // position scale, matrix rows
    kDPost = 1 << 12,
    kDMtx = 1 << 13,     // s_mtxDirty / s_nrmDirty
    kDLine = 1 << 14,
    kDPass = 1 << 15,    // s_pass
    kDAll = (1 << 16) - 1,
};
u32 s_dirty = kDAll;
// What a material sets (the rest lies around it: where things are, lights, fog)
constexpr u32 kDLook = kDVp | kDFormat | kDChan | kDTev | kDTevConst | kDTex | kDPixel | kDMisc | kDPost | kDPass;
struct Look;
const Look* s_look = nullptr;     // drawing goes on with what is kept in this one, not with the registers (lookStart)
const Look* s_lookSet = nullptr;  // the one the chip is still set to
u32 s_lookLater = 0;              // what of s_dirty waits for lookEnd
bool s_tevTex = true;  // with kDTev: the kind of a texture, or something else that is in none of the registers, has changed
u32 s_mtxDirty[2] = {~0u, ~0u};
u32 s_nrmDirty = ~0u;

inline bool set(u32& reg, u32 v) {
    if (reg == v) return false;
    reg = v;
    return true;
}
float s_plane[3] = {0.f, 0.f, 16777214.f};  // zfreeze: depth = [0] x + [1] y + [2], back buffer pixels (referencePlane)
bool s_passFresh = true;  // nothing drawn since the last copy
int s_wantShiftY = 0;     // s_shiftY for passes that go to the screen
int s_shiftY = 0;    // screen rows below the EFB's (endFrame)

// 16:9: the picture stays 640 wide and the television stretches it. The game's cameras are made for
// that shape (hle_game.cpp setGameAspect, hle_CameraSetup); everything else is drawn a quarter
// narrower: other 3D shows more at the sides, flat things keep their shape (those that span the
// screen still do), and in flight the pieces of the HUD go to the side they are on.
constexpr float kWide = 4.f / 3.f;
bool s_wide = false;
bool s_toTexture = false;     // this pass is copied to a texture, not shown
bool s_hudSides = false;
float s_wideAspects[8];       // of the cameras made wider (noteWidenedAspect)
u32 s_wideAspectCount = 0;
struct Widening {
    float x = 1.f, offset = 1.f, add = 0.f;  // x' = x * x + add; offset: of a camera's shift to a side
    bool operator==(const Widening&) const = default;
} s_widening;
u8 s_negative = 0;  // RcKey::negative
inline u32 bits(u32 v, int at, int n) { return (v >> at) & ((1u << n) - 1); }

// --- the screen --------------------------------------------------------------------------------
int s_width = 640, s_height = 480;     // the back buffer
float s_scaleX = 1.f, s_scaleY = 1.f;  // back buffer pixels a GX pixel
int s_bias = 340;                      // the SDK's offset of screen coordinates (gx_bridge.cpp sdkBiasExtra)
s32 s_boxX = 0, s_boxY = 0;            // the scissor box offset: screen = EFB + offset

u64 s_frames = 0;
bool s_ready = false;
u32 s_frameFence = 0;
bool s_topCopied = false;
int s_doneTop = 0, s_doneBottom = 0;   // screen rows a finished pass of this frame holds
int s_drawnTop = 0x7FFF, s_drawnBottom = -1;  // rows drawn to since they were cleared
int s_clipTop = 0, s_clipBottom = 0;   // rows the current scissor lets through (back buffer pixels)
u32 s_draws = 0, s_batches = 0, s_verts = 0;
u64 s_vertWork = 0, s_listWork = 0;  // vertices times the length of their programs: all, those of display lists

// Where commands go: to the GPU's push buffer, or while something is prepared to be sent more than once into memory
u32* s_capture = nullptr;
bool s_running = false;  // (runDraw)
void runEnd();
inline u32* reserve(u32 n) {
    if (s_capture) return s_capture;
    if (s_running) runEnd();
    return r2gpu_reserve(n);
}
inline void commit(u32* p) {
    if (s_capture) s_capture = p;
    else r2gpu_commit(p);
}
inline u32* put(u32* p, u32 method, u32 v) {
    p[0] = R2_M(method, 1);
    p[1] = v;
    return p + 2;
}
inline u32* putf(u32* p, float v) {
    memcpy(p, &v, 4);
    return p + 1;
}

// --- batches -----------------------------------------------------------------------------------
u32 s_open = 0;  // the NV2A primitive of the open batch, 0: none
void endBatch() {
    if (!s_open) return;
    u32* p = reserve(2);
    p = put(p, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END);
    commit(p);
    s_open = 0;
}

// Whether two of the same are the same: a few words, most of the time different in one of the first
template <class T> inline bool sameWords(const T& a, const T& b) {
    static_assert(sizeof(T) % 4 == 0 && alignof(T) <= 4);
    const u32 *p = reinterpret_cast<const u32*>(&a), *q = reinterpret_cast<const u32*>(&b);
    for (u32 i = 0; i < sizeof(T) / 4; i++)
        if (p[i] != q[i]) return false;
    return true;
}

// --- vertex programs ----------------------------------------------------------------------------
// What was generated, by key. A frame of Hoth changes it thousands of times.
template <class T, int Max> struct Programs {
    T* list[Max];
    int count = 0;
    u32 generation = 0;  // (changes whenever one is made: another may have gone for it)

    // the program for the key (hash: of it); null: to be generated, made says where
    template <class K> T* find(const K& k, u32 hash, T*& made) {
        s16* p = &bucket[(hash ^ hash >> 9 ^ hash >> 18) & 255];
        for (int i = *p - 1; i >= 0; i = next[i] - 1)
            if (hashes[i] == hash && !memcmp(&list[i]->key, &k, sizeof k)) return list[i]->used = true, list[i];
        int i;
        if (count < Max) {
            list[i = count++] = new T;
        } else {  // full: one that was not used for a while goes
            while (list[clock % Max]->used) list[clock++ % Max]->used = false;
            i = int(clock++ % Max);
            for (s16& b : bucket)
                for (s16* q = &b; *q; q = &next[*q - 1])
                    if (*q == i + 1) {
                        *q = next[i];
                        break;
                    }
            *list[i] = T{};
        }
        generation++;
        hashes[i] = hash;
        next[i] = *p;
        *p = s16(i + 1);
        made = list[i];
        made->key = k;
        made->serial = ++serials;
        return nullptr;
    }

private:
    u32 hashes[Max];
    s16 next[Max], bucket[256] = {};  // + 1; 0: none
    u32 clock = 0, serials = 0;
};
inline u32 hashOf(const void* p, u32 bytes, u32 h = 0) {
    const u32* w = static_cast<const u32*>(p);
    for (u32 i = 0; i < bytes / 4; i++) h = ((h << 5) | (h >> 27)) * 0x85EBCA77u + w[i];
    return h;
}

constexpr int kVpMax = 96, kVpSlots = 136;
Programs<VpProgram, kVpMax> s_vps;
VpProgram* s_vp = nullptr;
int s_vpNext = 0;  // where the next program goes in the GPU's memory

struct VertexFormat {
    u32 stride = 0;       // dwords pushed a vertex
    u32 fmt[16];          // NV097_SET_VERTEX_DATA_ARRAY_FORMAT
};
u32 s_lastFormat[16];

void loadVp(VpProgram* v) {
    if (v->at < 0) {
        const int n = v->length;
        if (s_vpNext + n > kVpSlots) s_vpNext = 0;
        for (int i = 0; i < s_vps.count; i++) {  // what lies there goes
            VpProgram* o = s_vps.list[i];
            if (o->at >= 0 && o->at < s_vpNext + n && s_vpNext < o->at + o->length) o->at = -1;
        }
        v->at = s16(s_vpNext);
        s_vpNext += n;
        u32* p = r2gpu_reserve(2 + n * 5);  // (at once, not with what is captured: runStart)
        p = put(p, NV097_SET_TRANSFORM_PROGRAM_LOAD, v->at);
        for (int i = 0; i < n; i += 8) {
            const int k = std::min(8, n - i);
            *p++ = R2_M(NV097_SET_TRANSFORM_PROGRAM, 4 * k);
            simd::copyOut(p, v->code + 4 * i, 4 * k);
            p += 4 * k;
        }
        r2gpu_commit(p);
    }
}
void uploadVp(VpProgram* v) {
    loadVp(v);
    u32* p = reserve(2);
    p = put(p, NV097_SET_TRANSFORM_PROGRAM_START, v->at);
    commit(p);
}

VpProgram* findVp(const VpKey& k) {
    VpProgram* v;
    if (VpProgram* old = s_vps.find(k, hashOf(&k, sizeof k & ~3u), v)) return old;
    v->at = -1;
    vpGenerate(*v);
    return v;
}

// constants [first, first + n): four floats each
u32* constants(u32* p, u32 first, u32 n) {
    p = put(p, NV097_SET_TRANSFORM_CONSTANT_LOAD, first);
    *p++ = R2_M(NV097_SET_TRANSFORM_CONSTANT, 4 * n);
    return p;
}

// --- register combiners ---------------------------------------------------------------------------
constexpr int kRcMax = 256;
Programs<RcProgram, kRcMax> s_rcs;
RcProgram* s_rc = nullptr;
// A setup that needs more than one pass (nv2a_rc.h) has its geometry drawn once a pass
int s_pass = 0, s_passes = 1;
u16 s_part = 0;          // what this pass does (0: everything)
u16 s_setupCoords = 0;   // the texture coordinates of all passes

#ifdef R2_XBOX_SERIAL
constexpr bool kLogSetups = true;
#else
constexpr bool kLogSetups = false;
#endif
RcProgram* findRc(const RcKey& k) {
    u32 h = hashOf(&k, 4, k.part * 0x9E3779B1u + k.negative + (k.holes << 8));
    h = hashOf(k.color, 4 * k.stages, h), h = hashOf(k.alpha, 4 * k.stages, h);
    h = hashOf(k.konst, 2 * k.stages, hashOf(k.order, 2 * k.stages, h));
    RcProgram* r;
    if (RcProgram* old = s_rcs.find(k, h, r)) return old;
    rcGenerate(*r);
    if (!k.part && (kLogSetups || (r->approximate && !r->passes))) {
        static int logs = 0;
        if (logs++ < 200) {
            char t[640];
            int n = snprintf(t, sizeof t, "%s %u: %u stages, %u units, %u combiners, %u channels %04X %04X;", r->passes ? "split TEV setup" : r->approximate ? "approximate TEV setup" : "TEV setup",
                             s_rcs.count, k.stages, r->units, r->count, s_xr[0x09].u, s_xr[0x0E].u, s_xr[0x10].u);
            for (int i = 0; i < k.stages && n < 600; i++) n += snprintf(t + n, sizeof t - n, " %06X %06X %03X %03X;", k.color[i], k.alpha[i], k.order[i], k.konst[i]);
            logf("gfx", "%s", t);
        }
    }
    return r;
}

// --- vertices --------------------------------------------------------------------------------------
// The conversion of a vertex, worked out when the format changes: one step an attribute
enum Step : u8 {
    sSkip,       // bytes of the stream that are not used
    sPosS16, sPosS8, sPosU8, sPosF32, sPosU16,
    sNrmS8, sNrmS16, sNrmF32,
    sColor,
    sTexS16, sTexS8, sTexU8, sTexU16, sTexF32,
};
struct Op {
    Step step;
    u8 count;     // components
    u8 index;     // bytes of an index in the stream (0: direct)
    u8 bytes;     // of the data
    u8 color;     // color format
    u8 array;     // CP array
    float scale;  // for the ones sent as floats
};
struct Loader {
    Op ops[12];
    int count = 0;
    u32 mtxBytes = 0;      // matrix index bytes at the start
    bool pn = false;       // the first is the position matrix's
    u8 texIdx[4];          // for units 0..3: byte of the texture matrix index, 0xFF none
    bool texIdxUsed = false;
    bool posShort = false;
    u32 dwords = 0;        // written a vertex
    u32 fmt[16];
    u8 slotAt[16];         // where in a vertex, dwords; 0xFF: not in it
    float posScale = 1.f, texScale[4] = {1.f, 1.f, 1.f, 1.f};
    bool normal = false;
    bool ground = false;   // the chip reads the vertices itself (groundRoom)
    u8 colors = 0;
    u8 texIn[4];           // GX texture coordinate sets the units read, by input slot
    int texInCount = 0;
    u16 arrays = 0;        // the CP arrays it indexes, a bit each
    u32 id = 0;            // never the same for two loaders
    bool used = true;      // lately
    u32 key[8] = {};       // what it was made for (selectLoader)
    const u8* (__cdecl* code)(const u8* s, u32 n, u32* out) = nullptr;  // the steps as machine code
};
constexpr int kLoaders = 96;
Loader s_loaders[kLoaders];
int s_loaderCount = 0;
Loader s_noLoader;
Loader* s_load = &s_noLoader;
const u8* s_array[12];     // host pointers of the vertex arrays
u32 s_arrayStride[12];
u32 s_vatIndex = 0;        // the vertex format the loader is for

// The heightmap terrain's vertices (ground_xbox.h)
struct Ground {
    u32 guest = 0;                    // the game's buffers: their physical address
    u32 bytes = 0, vertices = 0;
    GroundVertex* buffer[2] = {};     // write-combined
    u32 phys[2] = {}, fence[2] = {};
    void* mapped = nullptr;
    int now = 0;
    u32 bound = 0;                    // where the chip reads at present
    bool has(u32 addr) const { return addr - guest < bytes; }
} s_ground;
void groundBind() {  // where the vertices are
    const u32 at = s_ground.phys[s_ground.now];
    if (s_ground.bound == at) return;
    s_ground.bound = at;
    u32* p = reserve(8);
    const auto slot = [&](u32 i, u32 offset) { p = put(p, NV097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * i, at + offset); };
    slot(0, 0), slot(2, 8);
    slot(3, 12), slot(4, 4);
    commit(p);
}
constexpr u32 kBreakVertexCache = 0x1710, kArrayElement16 = 0x1800, kArrayElement32 = 0x1808;

float fracScale(u32 frac) { return 1.f / float(1u << frac); }

constexpr u32 kCodeBytes = 768;
u8 s_loaderCode[kLoaders][kCodeBytes];  // (nothing on this machine keeps data from being run)
void compileLoader(Loader& L, u8* at);

void buildLoader(Loader& L, u32 lo, u32 hi, u32 A, u32 B, u32 C, u8 wanted, const u8* texIdx) {
    L = Loader{};
    for (u32& f : L.fmt) f = NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_F;
    memset(L.slotAt, 0xFF, sizeof L.slotAt);
    const auto attr = [&](int slot, u32 type, u32 size, u32 dwords) {
        L.slotAt[slot] = u8(L.dwords);
        L.fmt[slot] = type | (size << 4);
        L.dwords += dwords;
    };
    const auto add = [&](Step st, u32 mode, u32 bytes, u32 count, u32 array, float scale = 1.f, u32 color = 0) {
        if (mode > 1) L.arrays |= u16(1u << array);
        L.ops[L.count++] = {st, u8(count), u8(mode == 1 ? 0 : mode - 1), u8(bytes), u8(color), u8(array), scale};
    };
    L.pn = lo & 1;
    memcpy(L.texIdx, texIdx, sizeof L.texIdx);
    for (int u = 0; u < 4; u++) L.texIdxUsed |= texIdx[u] != 0xFF;
    L.mtxBytes = u32(__builtin_popcount(lo & 0x1FF));
    // position
    {
        const u32 mode = (lo >> 9) & 3, count = (A & 1) ? 3 : 2, f = (A >> 1) & 7, frac = (A >> 4) & 31;
        if (mode) {
            static const Step st[8] = {sPosU8, sPosS8, sPosU16, sPosS16, sPosF32, sPosF32, sPosF32, sPosF32};
            static const u8 size[8] = {1, 1, 2, 2, 4, 4, 4, 4};
            L.posShort = f == 0 || f == 1 || f == 3;
            add(st[f], mode, size[f] * count, count, 0, f == 2 ? fracScale(frac) : 1.f);
            L.posScale = L.posShort ? fracScale(frac) : 1.f;
            if (L.posShort) attr(0, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S32K, 4, 2);
            else {
                attr(0, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_F, 3, 3);
                if (L.pn) attr(1, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S32K, 2, 1);
            }
        }
    }
    // normal (of a normal, binormal, tangent set: the normal)
    if (const u32 mode = (lo >> 11) & 3) {
        const u32 f = (A >> 10) & 7;
        const bool nbt = (A >> 9) & 1, three = nbt && (A >> 31);
        const Step st = f == 1 || f == 0 ? sNrmS8 : f == 4 ? sNrmF32 : sNrmS16;
        const u32 size = f <= 1 ? 1 : f == 4 ? 4 : 2;
        add(st, mode, size * 3, 3, 1);
        L.normal = true;
        attr(2, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_CMP, 1, 1);
        if (nbt) {
            if (mode == 1) add(sSkip, 1, size * 6, 0, 1);
            else if (three) add(sSkip, 1, 2 * (mode - 1), 0, 1);
        }
    }
    for (u32 i = 0; i < 2; i++) {
        const u32 mode = (lo >> (13 + 2 * i)) & 3;
        if (!mode) continue;
        const u32 f = (A >> (i ? 18 : 14)) & 7;
        static const u8 size[8] = {2, 3, 4, 2, 3, 4, 0, 0};
        add(sColor, mode, size[f], 4, 2 + i, 1.f, f);
        L.colors |= u8(1 << i);
        attr(3 + i, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_D3D, 4, 1);
    }
    const struct {
        u32 count, fmt, frac;
    } tex[8] = {
        {(A >> 21) & 1, (A >> 22) & 7, (A >> 25) & 31}, {B & 1, (B >> 1) & 7, (B >> 4) & 31},
        {(B >> 9) & 1, (B >> 10) & 7, (B >> 13) & 31},  {(B >> 18) & 1, (B >> 19) & 7, (B >> 22) & 31},
        {(B >> 27) & 1, (B >> 28) & 7, C & 31},         {(C >> 5) & 1, (C >> 6) & 7, (C >> 9) & 31},
        {(C >> 14) & 1, (C >> 15) & 7, (C >> 18) & 31}, {(C >> 23) & 1, (C >> 24) & 7, (C >> 27) & 31},
    };
    // the sets go out in the order of the stream: which input slot each is, is fixed by that
    for (u32 i = 0; i < 8; i++) {
        const u32 mode = (hi >> (2 * i)) & 3;
        if (!mode) continue;
        static const u8 size[8] = {1, 1, 2, 2, 4, 4, 4, 4};
        const u32 f = tex[i].fmt, count = tex[i].count ? 2 : 1, bytes = size[f] * count;
        if (!(wanted >> i & 1) || L.texInCount == 4) {
            add(sSkip, 1, mode == 1 ? bytes : mode - 1, 0, 4 + i);
            continue;
        }
        static const Step st[8] = {sTexU8, sTexS8, sTexU16, sTexS16, sTexF32, sTexF32, sTexF32, sTexF32};
        const int slot = L.texInCount++;
        L.texIn[slot] = u8(i);
        const float k = f < 4 ? fracScale(tex[i].frac) : 1.f;
        add(st[f], mode, bytes, count, 4 + i, f == 2 ? k : 1.f);
        L.texScale[slot] = f == 2 ? 1.f : k;
        if (f == 2 || f >= 4) attr(9 + slot, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_F, 2, 2);
        else attr(9 + slot, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S32K, 2, 1);
    }
    if (L.texIdxUsed) attr(15, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S32K, 4, 2);
    for (u32& f : L.fmt)
        if (f >> 4) f |= (L.dwords * 4) << 8;
}

// The loader for draws from the ground's vertex buffer
void groundLoader(Loader& L, u32 lo, u32 A, const u8* texIdx) {
    buildLoader(L, lo, 0, A, 0, 0, 0, texIdx);
    L.ground = true;
    for (u32& f : L.fmt)
        if (f >> 4) f = (f & 0xFF) | sizeof(GroundVertex) << 8;
}

// The loader for the vertex format and what the units read of it
void selectLoader(u32 vat) {
    const u32 lo = s_sizer.vcdLo;
    u8 wanted = 0, texIdx[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    for (u32 u = 0; u < s_rc->units; u++) {
        const u32 coord = s_rc->unit[u].coord, g = s_xr[0x40 + coord].u, type = (g >> 4) & 7, row = (g >> 7) & 31;
        if (type <= 1 && row >= 5 && row < 13) wanted |= u8(1u << (row - 5));
        if (s_rc->unit[u].shadow && s_rc->unit[u].shadow != kFarShadow) {
            const u32 zr = bits(s_xr[0x40 + s_rc->unit[u].shadow - 1].u, 7, 5);
            if (zr >= 5 && zr < 13) wanted |= u8(1u << (zr - 5));
        }
        // (where in the vertex its matrix index is)
        if (coord < 8 && (lo >> (1 + coord) & 1)) texIdx[u] = u8(__builtin_popcount(lo & ((2u << coord) - 1)));
    }
    if (s_part)  // the same vertices for every pass
        for (u32 m = s_setupCoords; m; m &= m - 1) {
            const u32 g = s_xr[0x40 + __builtin_ctz(m)].u, row = (g >> 7) & 31;
            if (((g >> 4) & 7) <= 1 && row >= 5 && row < 13) wanted |= u8(1u << (row - 5));
        }
    const bool ground = (lo >> 9 & 3) == 3 && s_ground.has(s_cp[0xA0] & 0x03FFFFFF);
    u32 key[8] = {lo, s_sizer.vcdHi, s_sizer.vatA[vat], s_sizer.vatB[vat], s_sizer.vatC[vat], wanted, 0, ground ? 2u : 1u};
    memcpy(&key[6], texIdx, 4);
    if (sameWords(s_load->key, key)) return;
    const u32 hash = (key[0] ^ key[1] * 5 ^ key[2] * 9 ^ key[3] * 17 ^ key[4] * 33 ^ key[5] << 24 ^ key[6]) * 0x9E3779B1u;
    static u32 hashes[kLoaders];
    static u8 lately[64];  // by the hash's top: where one was found
    u8& guess = lately[hash >> 26];
    if (hashes[guess] == hash && guess < s_loaderCount && sameWords(s_loaders[guess].key, key)) {
        s_load = &s_loaders[guess], s_load->used = true;
        return;
    }
    for (int i = 0; i < s_loaderCount; i++)
        if (hashes[i] == hash && sameWords(s_loaders[i].key, key)) {
            s_load = &s_loaders[guess = u8(i)], s_load->used = true;
            return;
        }
    static u32 made = 0, clock = 0;
    if (s_loaderCount == kLoaders)
        while (s_loaders[clock % kLoaders].used) s_loaders[clock++ % kLoaders].used = false;
    Loader& L = s_loaders[s_loaderCount < kLoaders ? s_loaderCount++ : clock++ % kLoaders];
    L.used = true;
    if (ground) {
        groundLoader(L, lo, key[2], texIdx);
    } else {
        buildLoader(L, lo, key[1], key[2], key[3], key[4], wanted, texIdx);
        compileLoader(L, s_loaderCode[&L - s_loaders]);
    }
    memcpy(L.key, key, sizeof key);
    hashes[&L - s_loaders] = hash;
    L.id = ++made;
    s_load = &L;
}

inline u32 swap16x2(u32 v) { return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu); }  // two big-endian halfwords
inline u32 load32(const u8* p) {
    u32 v;
    memcpy(&v, p, 4);
    return v;
}
inline u16 load16(const u8* p) {
    u16 v;
    memcpy(&v, p, 2);
    return v;
}
inline s16 bes16(const u8* p) { return s16(__builtin_bswap16(load16(p))); }
inline u32 pack3(int x, int y, int z) { return (u32(x) & 0x7FF) | ((u32(y) & 0x7FF) << 11) | (u32(z >> 1) << 22); }

u32 colorOf(const u8* s, u32 f) {  // -> A8R8G8B8
    switch (f) {
    case 0: {
        const u32 v = (s[0] << 8) | s[1], r = v >> 11, g = (v >> 5) & 63, b = v & 31;
        return 0xFF000000u | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    }
    case 1: case 2: return 0xFF000000u | (s[0] << 16) | (s[1] << 8) | s[2];
    case 3: return (u32(s[1] & 15) * 17 << 24) | (u32(s[0] >> 4) * 17 << 16) | (u32(s[0] & 15) * 17 << 8) | (s[1] >> 4) * 17;
    case 4: {
        const u32 v = (u32(s[0]) << 16) | (s[1] << 8) | s[2];
        const auto e = [](u32 c) { return c << 2 | c >> 4; };
        return (e(v & 63) << 24) | (e(v >> 18) << 16) | (e((v >> 12) & 63) << 8) | e((v >> 6) & 63);
    }
    default: {
        const u32 v = __builtin_bswap32(load32(s));  // RGBA
        return (v >> 8) | (v << 24);
    }
    }
}

// The normal of the last vertex that had one: the GameCube lights vertices without a normal with
// it (the film behind the title screen relies on that)
u32 s_lastNormal = 0, s_setNormal = ~0u;

const u8* convertByStep(const u8* s, u32 n, u32*& out) {
    const Loader& L = *s_load;
    u32* d = out;
    for (u32 v = 0; v < n; v++) {
        const u8* mtx = s;
        s += L.mtxBytes;
        const u32 pn = L.pn ? mtx[0] & 63 : 0;
        for (int i = 0; i < L.count; i++) {
            const Op& o = L.ops[i];
            const u8* a;
            if (!o.index) {
                a = s;
                s += o.bytes;
            } else {
                u32 x;
                if (o.index == 1) x = *s++;
                else x = (s[0] << 8) | s[1], s += 2;
                a = s_array[o.array] + x * s_arrayStride[o.array];
            }
            switch (o.step) {
            case sSkip: break;
            case sPosS16:
                *d++ = swap16x2(load32(a));
                *d++ = (o.count == 3 ? __builtin_bswap16(load16(a + 4)) : 0u) | (pn << 16);
                break;
            case sPosS8:
                *d++ = u32(u16(s8(a[0]))) | (u32(u16(s8(a[1]))) << 16);
                *d++ = (o.count == 3 ? u32(u16(s8(a[2]))) : 0u) | (pn << 16);
                break;
            case sPosU8:
                *d++ = a[0] | (u32(a[1]) << 16);
                *d++ = (o.count == 3 ? a[2] : 0u) | (pn << 16);
                break;
            case sPosU16:
                for (int k = 0; k < 3; k++) d = putf(d, k < o.count ? float(__builtin_bswap16(load16(a + 2 * k))) * o.scale : 0.f);
                if (L.pn) *d++ = pn;
                break;
            case sPosF32:
                d[0] = __builtin_bswap32(load32(a));
                d[1] = __builtin_bswap32(load32(a + 4));
                d[2] = o.count == 3 ? __builtin_bswap32(load32(a + 8)) : 0;
                d += 3;
                if (L.pn) *d++ = pn;
                break;
            case sNrmS8: *d++ = s_lastNormal = pack3(s8(a[0]) * 8, s8(a[1]) * 8, s8(a[2]) * 8); break;
            case sNrmS16: *d++ = s_lastNormal = pack3(bes16(a) >> 5, bes16(a + 2) >> 5, bes16(a + 4) >> 5); break;
            case sNrmF32: {
                Word w[3];
                for (int k = 0; k < 3; k++) w[k].u = __builtin_bswap32(load32(a + 4 * k));
                const auto q = [](float f) { return int(std::clamp(f, -1.f, 1.f) * 1022.f); };
                *d++ = s_lastNormal = pack3(q(w[0].f), q(w[1].f), q(w[2].f));
                break;
            }
            case sColor: *d++ = colorOf(a, o.color); break;
            case sTexS16: *d++ = o.count == 2 ? swap16x2(load32(a)) : u32(__builtin_bswap16(load16(a))); break;
            case sTexS8: *d++ = u32(u16(s8(a[0]))) | (o.count == 2 ? u32(u16(s8(a[1]))) << 16 : 0); break;
            case sTexU8: *d++ = a[0] | (o.count == 2 ? u32(a[1]) << 16 : 0); break;
            case sTexU16:
                d = putf(d, float(__builtin_bswap16(load16(a))) * o.scale);
                d = putf(d, o.count == 2 ? float(__builtin_bswap16(load16(a + 2))) * o.scale : 0.f);
                break;
            case sTexF32:
                d[0] = __builtin_bswap32(load32(a));
                d[1] = o.count == 2 ? __builtin_bswap32(load32(a + 4)) : 0;
                d += 2;
                break;
            }
        }
        if (L.texIdxUsed) {
            const auto ix = [&](int u) { return L.texIdx[u] == 0xFF ? 60u : u32(mtx[L.texIdx[u]] & 63); };
            *d++ = ix(0) | (ix(1) << 16);
            *d++ = ix(2) | (ix(3) << 16);
        }
    }
    out = d;
    return s;
}

// The same as machine code, made once for a loader: four to six times faster. esi the stream, edi
// what is written, ebx vertices left, ebp the position matrix; every offset is known.
float s_jitFloat;
const float kJitOne = 1.f, kJitMinusOne = -1.f, kJitNormal = 1022.f;

void compileLoader(Loader& L, u8* at) {
    using R = X86;
    X86 a(at, kCodeBytes);
    a.push(R::ebx), a.push(R::esi), a.push(R::edi), a.push(R::ebp);
    a.fromStack(R::esi, 20), a.fromStack(R::ebx, 24), a.fromStack(R::edi, 28);
    const u8* const top = a.p;
    s32 in = s32(L.mtxBytes), out = 0;
    if (L.pn) a.loadU8(R::ebp, R::esi, 0), a.and_(R::ebp, 63);
    for (int i = 0; i < L.count; i++) {
        const Op& o = L.ops[i];
        R::Reg base = R::esi;
        s32 off = in;
        if (!o.index) {
            in += o.bytes;
        } else {
            if (o.step != sSkip) {
                if (o.index == 1) a.loadU8(R::ecx, R::esi, in);
                else a.loadU16(R::ecx, R::esi, in), a.swap16(R::ecx);
                a.imul(R::ecx, &s_arrayStride[o.array]);
                a.add(R::ecx, &s_array[o.array]);
            }
            in += o.index;
            base = R::ecx, off = 0;
        }
        const auto put = [&](R::Reg r) { a.store(R::edi, out, r), out += 4; };
        const auto matrix = [&](R::Reg r) {  // the position matrix in the upper half
            if (L.pn) a.mov(R::edx, R::ebp), a.shl(R::edx, 16), a.or_(r, R::edx);
        };
        const auto pairOf16 = [&] { a.load(R::eax, base, off), a.bswap(R::eax), a.rol(R::eax, 16), put(R::eax); };
        switch (o.step) {
        case sSkip: break;
        case sPosS16:
            pairOf16();
            if (o.count == 3) a.loadU16(R::eax, base, off + 4), a.swap16(R::eax), matrix(R::eax), put(R::eax);
            else if (L.pn) a.mov(R::eax, R::ebp), a.shl(R::eax, 16), put(R::eax);
            else a.store(R::edi, out, 0u), out += 4;
            break;
        case sPosF32: case sTexF32:
            for (u32 k = 0; k < (o.step == sPosF32 ? 3u : 2u); k++)
                if (k < o.count) a.load(R::eax, base, off + s32(4 * k)), a.bswap(R::eax), put(R::eax);
                else a.store(R::edi, out, 0u), out += 4;
            if (o.step == sPosF32 && L.pn) put(R::ebp);
            break;
        case sNrmS8: case sNrmS16: case sNrmF32:
            for (int k = 0; k < 3; k++) {
                if (o.step == sNrmS8) {
                    a.loadS8(R::eax, base, off + k), a.shl(R::eax, 3);
                } else if (o.step == sNrmS16) {
                    a.loadU16(R::eax, base, off + 2 * k), a.swap16(R::eax), a.signed16(R::eax), a.sar(R::eax, 5);
                } else {
                    a.load(R::eax, base, off + 4 * k), a.bswap(R::eax), a.store(&s_jitFloat, R::eax);
                    a.movss(&s_jitFloat), a.minss(&kJitOne), a.maxss(&kJitMinusOne), a.mulss(&kJitNormal), a.toInt(R::eax);
                }
                if (k < 2) a.and_(R::eax, 0x7FF);
                else a.sar(R::eax, 1);
                if (k) a.shl(R::eax, k == 1 ? 11 : 22), a.or_(R::edx, R::eax);
                else a.mov(R::edx, R::eax);
            }
            a.store(&s_lastNormal, R::edx);
            put(R::edx);
            break;
        case sColor:
            if (o.color == 1) {  // (three bytes: the fourth may lie outside)
                a.loadU16(R::eax, base, off), a.swap16(R::eax), a.shl(R::eax, 8);
                a.loadU8(R::edx, base, off + 2), a.or_(R::eax, R::edx), a.or_(R::eax, 0xFF000000u);
            } else if (o.color == 2) {
                a.load(R::eax, base, off), a.bswap(R::eax), a.ror(R::eax, 8), a.or_(R::eax, 0xFF000000u);
            } else if (o.color == 5) {
                a.load(R::eax, base, off), a.bswap(R::eax), a.ror(R::eax, 8);
            } else {
                return;
            }
            put(R::eax);
            break;
        case sTexS16:
            if (o.count == 2) pairOf16();
            else a.loadU16(R::eax, base, off), a.swap16(R::eax), put(R::eax);
            break;
        case sTexU16:
            for (int k = 0; k < 2; k++) {
                if (k < o.count) a.loadU16(R::eax, base, off + 2 * k), a.swap16(R::eax), a.toFloat(R::eax), a.mulss(&o.scale), a.storess(R::edi, out);
                else a.store(R::edi, out, 0u);
                out += 4;
            }
            break;
        case sTexS8: case sTexU8:
            if (o.step == sTexS8) a.loadS8(R::eax, base, off), a.and_(R::eax, 0xFFFF);
            else a.loadU8(R::eax, base, off);
            if (o.count == 2) {
                if (o.step == sTexS8) a.loadS8(R::edx, base, off + 1);
                else a.loadU8(R::edx, base, off + 1);
                a.shl(R::edx, 16), a.or_(R::eax, R::edx);
            }
            put(R::eax);
            break;
        default: return;  // (rare: by step)
        }
    }
    if (L.texIdxUsed)
        for (int u = 0; u < 4; u += 2) {
            const auto row = [&](R::Reg r, int u) {
                if (L.texIdx[u] == 0xFF) a.b(u8(0xB8 + r)), a.d(60);
                else a.loadU8(r, R::esi, L.texIdx[u]), a.and_(r, 63);
            };
            row(R::eax, u), row(R::edx, u + 1);
            a.shl(R::edx, 16), a.or_(R::eax, R::edx), a.store(R::edi, out, R::eax), out += 4;
        }
    a.add(R::esi, u32(in)), a.add(R::edi, u32(out));
    a.loop(R::ebx, top);
    a.mov(R::eax, R::esi);
    a.pop(R::ebp), a.pop(R::edi), a.pop(R::esi), a.pop(R::ebx), a.ret();
    if (a.full || out != s32(4 * L.dwords)) return;
    L.code = reinterpret_cast<decltype(L.code)>(at);
}

const u8* convert(const u8* s, u32 n, u32*& out) {
    if (!s_load->code || !n) return convertByStep(s, n, out);
    if (kLogSetups) {  // test builds: every so often, whether both ways agree
        static u32 turn = 0, wrong = 0;
        static u32 other[64];
        if (!(++turn & 1023) && s_load->dwords <= 32) {
            u32 *x = other, *y = other + 32;
            const u8 *e = convertByStep(s, 1, x), *f = s_load->code(s, 1, y);
            if ((e != f || memcmp(other, other + 32, 4 * s_load->dwords)) && wrong++ < 10) logf("gfx", "the vertex code of loader %u differs from its steps", s_load->id);
        }
    }
    const u8* e = s_load->code(s, n, out);
    out += n * s_load->dwords;
    return e;
}

// --- state ----------------------------------------------------------------------------------------
u32 matrixRow(u32 coord) {  // the texture matrix row of a coordinate (0x3C: identity)
    return coord < 4 ? bits(s_xr[0x18].u, 6 + 6 * coord, 6) : bits(s_xr[0x19].u, 6 * (coord - 4), 6);
}

bool bindTextures(VpKey& k, bool look = false);
void unbind();

u8 s_lightFlags[8];  // VpKey::lightFlags of each light
u32 s_lightNew = 255;   // a bit a light written since
u32 s_lightSend = 255;  // those the chip does not have yet
void lightsLook() {
    for (; s_lightNew; s_lightNew &= s_lightNew - 1) {
        const u32 l = u32(__builtin_ctz(s_lightNew));
        const Word* w = &s_xf[0x600 + 16 * l];
        const u8 f = u8((w[4].f == 1.f && w[5].f == 0.f && w[6].f == 0.f ? 1 : 0) | (w[7].f == 1.f && w[8].f == 0.f && w[9].f == 0.f ? 2 : 0));
        if (f != s_lightFlags[l]) s_lightFlags[l] = f, s_dirty |= kDVp;
    }
}

// Where depth was copied to lately (shadow maps): textures there are compared with, not read
u32 s_depthCopies[64];
u32 s_depthFilter[8];  // a bit a hash of the addresses
int s_depthCopyNext = 0;
u32 depthHash(u32 a) { return (a >> 5 ^ a >> 11 ^ a >> 17) & 255; }
bool isDepthCopy(u32 image3) {
    const u32 a = (image3 & 0xFFFFFF) << 5, h = depthHash(a);
    if (!(s_depthFilter[h >> 5] >> (h & 31) & 1) || !a) return false;
    for (const u32 d : s_depthCopies)
        if (d == a) return true;
    return false;
}
void noteCopy(u32 addr, bool depth) {
    if (isDepthCopy(addr >> 5) == depth) return;
    s_dirty |= kDTev, s_tevTex = true;
    if (depth) s_depthCopies[s_depthCopyNext++ & 63] = addr;
    memset(s_depthFilter, 0, sizeof s_depthFilter);
    for (u32& d : s_depthCopies) {
        if (d == addr && !depth) d = 0;
        const u32 h = depthHash(d);
        if (d) s_depthFilter[h >> 5] |= 1u << (h & 31);
    }
}

// Passes into textures (shadow maps, the radar) stay where the game puts them: they show by
// their scissor, narrower than the screen
void choosePlace() {
    s_passFresh = false;
    const int width = int(bits(s_bp[0x21], 12, 11)) - int(bits(s_bp[0x20], 12, 11)) + 1;
    const int shift = width < 600 ? 0 : s_wantShiftY;
    if (s_wide && s_toTexture != (width < 600)) s_toTexture = width < 600, s_dirty |= kDProj | kDScissor;
    if (shift != s_shiftY) s_shiftY = shift, s_dirty |= kDProj | kDScissor;
}

// Whether what is drawn just replaces what is there: then it can be done in several passes
bool drawsPlain() {
    return (s_bp[0x41] & 0x80B) == 8 && !(s_sizer.vcdLo & 0x1FE);
}
// Whether the alpha test can leave something out
bool drawsCut() {
    const u32 ac = s_bp[0xF3], f0 = bits(ac, 16, 3), f1 = bits(ac, 19, 3), op = bits(ac, 22, 2);
    return !(op == 0 ? f0 == 7 && f1 == 7 : op == 1 && (f0 == 7 || f1 == 7));
}

// Whether it is blended by its alpha over what is there: that can go through the back buffer's own alpha
bool drawsByAlpha() {
    const u32 b = s_bp[0x41], ac = s_bp[0xF3], sf = bits(b, 8, 3), df = bits(b, 5, 3);
    return (b & 0x809) == 9 && (s_bp[0x43] & 7) != 1 && r2gpu_cfg.bytesPerPixel == 4 && (ac & 0xC00000) == 0 && bits(ac, 16, 3) == 7 && bits(ac, 19, 3) == 7 &&
           (sf == 4 || sf == 5 || sf < 2) && (df == 4 || df == 5 || df < 2) && !(s_sizer.vcdLo & 0x1FE);
}

void selectPrograms() {
    // the combiners first: they say which textures and coordinates are used
    static RcKey k;
    static struct {
        RcProgram* r;
        u16 part;
    } known[4];  // the passes' programs for this key
    static u32 knownIn = ~0u;
    static u16 parts[4];
    static bool masks, cuts, stacks, unfit;
    static int splits = 0;
    if (s_lightNew) lightsLook();
    // (often it is what it was: the game sets a default, then what it wants)
    static u32 raw[1 + 32 + 8 + 8 + 2];
    bool same = !s_tevTex;
    if (s_dirty & (kDTev | kDFog)) {
        const u32 stages = bits(s_bp[0], 10, 4) + 1;
        u32* r = raw;
        const auto look = [&](u32 v) { same &= *r == v, *r++ = v; };
        look(stages), look(bits(s_bp[0xF1], 21, 3) != 0), look(s_negative);
        for (u32 i = 0; i < 8; i++) look(s_bp[0x28 + i]), look(s_bp[0xF6 + i]);
        for (u32 i = 0; i < 2 * stages; i++) look(s_bp[0xC0 + i]);
        s_tevTex = false;
    }
    if (s_dirty & (kDTev | kDFog) && !same) {
        static RcKey k0;
        RcKey& last = k;
        RcKey& k = k0;
        memset(&k, 0, sizeof k);
        k.stages = u8(std::min(16u, bits(s_bp[0], 10, 4) + 1));
        k.fog = bits(s_bp[0xF1], 21, 3) != 0;
        k.negative = s_negative;
        for (u32 i = 0; i < k.stages; i++) {
            k.color[i] = s_bp[0xC0 + 2 * i] & 0xFFFFFF;
            k.alpha[i] = s_bp[0xC1 + 2 * i] & 0xFFFFFF;
            k.order[i] = u16(bits(s_bp[0x28 + i / 2], i & 1 ? 12 : 0, 10));
            if (k.order[i] & 0x40) {
                const u32 m = k.order[i] & 7;
                if (bits(s_bp[(m < 4 ? 0x88 : 0xA4) + m], 20, 4) < 2) k.intensity |= u8(1u << m);
                if (isDepthCopy(s_bp[(m < 4 ? 0x94 : 0xB0) + m])) k.depthMaps |= u8(1u << m);
                if (bits(s_bp[(m < 4 ? 0x88 : 0xA4) + m], 20, 4) == 14 && texHoled(s_bp[(m < 4 ? 0x94 : 0xB0) + m])) k.holes |= u8(1u << m);
            }
            k.konst[i] = u16(bits(s_bp[0xF6 + i / 2], i & 1 ? 14 : 4, 10));
        }
        for (u32 t = 0; t < 4; t++) {
            const u32 rg = s_bp[0xF6 + 2 * t], ba = s_bp[0xF7 + 2 * t];
            k.swap[t][0] = rg & 3, k.swap[t][1] = (rg >> 2) & 3, k.swap[t][2] = ba & 3, k.swap[t][3] = (ba >> 2) & 3;
        }
        if (knownIn == ~0u || !sameWords(last, k)) {
            last = k;
            knownIn = ~0u;
            const RcProgram* r = findRc(k);
            splits = r->passes, masks = r->masks, cuts = r->cuts, stacks = r->stacks, unfit = r->approximate;
            memcpy(parts, r->parts, sizeof parts);
            s_setupCoords = 0;
            for (u32 i = 0; i < k.stages; i++)
                if (k.order[i] & 0x40) s_setupCoords |= u16(1u << (k.order[i] >> 3 & 7));
        }
    }
    if (s_dirty & (kDTev | kDFog | kDPixel | kDFormat | kDPass)) {
        const bool cut = drawsCut(), plain = splits && (!cut || cuts) && drawsPlain(), masked = masks && !plain && drawsByAlpha();
        const bool stacked = stacks && (s_bp[0x41] & 0x801) == 1;
        // (added to what is there: the highlights can be added after the rest)
        const bool added = splits == 2 && parts[1] == kGlow && !cut && (s_bp[0x41] & 0xFE1) == 0x121 && !(s_sizer.vcdLo & 0x1FE);
        const int passes = plain || added ? splits : masked ? splits + 1 : stacked ? 2 : 1;
        if (kLogSetups && unfit && !plain && !added && !masked && !stacked) {  // drawn with something left out
            static u32 seen[64];
            static int n = 0;
            const u32 h = s_bp[0x41] ^ s_bp[0xF3] * 7 ^ s_bp[0x40] << 24 ^ s_sizer.vcdLo * 77 ^ k.stages << 27;
            int i = 0;
            while (i < n && seen[i] != h) i++;
            if (i == n && n < 64)
                seen[n++] = h, logf("gfx", "not taken apart: blend %06X alpha %06X z %06X vcd %X stages %u color %06X.. fog %u, ways %d %u %u %u, masks %d cuts %d", s_bp[0x41], s_bp[0xF3], s_bp[0x40],
                                    s_sizer.vcdLo, k.stages, k.color[0], k.fog, splits, parts[0], parts[1], parts[2], masks, cuts);
        }
        const u16 part = plain || added ? u16(parts[s_pass] | (cut && !s_pass ? kCut : 0)) : masked ? (s_pass ? parts[s_pass - 1] : u16(kMask)) : stacked ? u16(s_pass ? kOver : kUnder) : 0;
        if (part != s_part || passes != s_passes) s_dirty |= kDPixel | kDFormat;
        s_part = part, s_passes = passes;
        if (knownIn != s_rcs.generation)
            for (auto& e : known) e = {nullptr, 0};
        RcProgram* r = nullptr;
        for (auto& e : known)
            if (e.r && e.part == part) r = e.r;
        if (!r) {
            k.part = part;
            r = findRc(k);
            k.part = 0;
            for (int i = 3; i; i--) known[i] = known[i - 1];
            known[0] = {r, part};
        }
        knownIn = s_rcs.generation;
        if (r != s_rc) {
            s_rc = r;
            s_dirty |= kDVp | kDFormat | kDTex | kDTevConst;
            u32* p = reserve(64);
            const u32 n = r->count;
            const auto put = [&](const u32* from) { for (u32 i = 0; i < n; i++) *p++ = from[i]; };
            *p++ = R2_M(NV097_SET_COMBINER_ALPHA_ICW, n);
            put(r->alphaIn);
            *p++ = R2_M(NV097_SET_COMBINER_SPECULAR_FOG_CW0, 2);
            *p++ = r->final0;
            *p++ = r->final1;
            *p++ = R2_M(NV097_SET_COMBINER_ALPHA_OCW, n);
            put(r->alphaOut);
            *p++ = R2_M(NV097_SET_COMBINER_COLOR_ICW, n);
            put(r->colorIn);
            *p++ = R2_M(NV097_SET_COMBINER_COLOR_OCW, n);
            put(r->colorOut);
            p = gfx::put(p, NV097_SET_COMBINER_CONTROL, n | (1u << 8) | (1u << 12) | (1u << 16));
            u32 modes = 0;
            for (u32 u = 0; u < r->units; u++) modes |= (r->unit[u].shadow ? 2u : 1u) << (5 * u);  // 2D, projective; with a third component, for a shadow map's comparison
            p = gfx::put(p, NV097_SET_SHADER_STAGE_PROGRAM, modes);
            commit(p);
        }
        s_dirty &= ~(kDTev | kDPass);
    }
    if (s_dirty & kDFormat) {
        const u32 was = s_load->id;
        selectLoader(s_vatIndex);
        if (s_load->id != was) s_dirty |= kDMisc | kDVp;
        if (!sameWords(s_lastFormat, s_load->fmt)) {
            memcpy(s_lastFormat, s_load->fmt, sizeof s_lastFormat);
            u32* p = reserve(17);
            *p++ = R2_M(NV097_SET_VERTEX_DATA_ARRAY_FORMAT, 16);
            memcpy(p, s_load->fmt, 64);
            commit(p + 16);
        }
        s_dirty &= ~kDFormat;
    }
    if ((s_dirty & (kDVp | kDTex)) == kDTex && s_vp && s_vp->at >= 0) {
        if (bindTextures(s_vp->key, true)) s_dirty &= ~kDTex;
        else unbind();  // (for another program: again)
    }
    if (s_dirty & (kDVp | kDTex)) {
        static VpKey k;
        memset(&k, 0, sizeof k);
        const Loader& L = *s_load;
        k.posShort = L.posShort;
        k.mtxIdx = L.pn;
        k.colors = L.colors;
        k.numChans = u8(std::min(2u, s_xr[0x09].u & 7));
        k.unread = u8(~s_rc->reads & 3);  // (a later pass of the ground does without the lighting)
        for (u32 u = 0; u < s_rc->units; u++) {
            const u32 type = bits(s_xr[0x40 + s_rc->unit[u].coord].u, 4, 3);
            if (type == 2 || type == 3) k.unread &= u8(~(1u << (type - 2)));
        }
        k.numUnits = s_rc->units;
        k.fog = s_rc->fog;
        bool lit = false;
        for (u32 i = 0; i < k.numChans; i++) {
            if (k.unread >> i & 1) continue;
            k.chan[i] = u16(s_xr[0x0E + i].u & 0x7FFF);
            k.chan[2 + i] = u16(s_xr[0x10 + i].u & 0x7FFF);
            for (const u32 c : {k.chan[i], k.chan[2 + i]})
                if (c & 2) {
                    lit = true;
                    const u32 lights = ((c >> 2) & 15) | (((c >> 11) & 15) << 4);
                    for (u32 m = lights; m; m &= m - 1) k.lightFlags[__builtin_ctz(m)] = s_lightFlags[__builtin_ctz(m)];
                }
        }
        k.normal = lit;
        for (u32 u = 0; u < k.numUnits; u++) {
            VpKey::Unit& t = k.unit[u];
            const u32 coord = s_rc->unit[u].coord, g = s_xr[0x40 + coord].u, type = bits(g, 4, 3), row = bits(g, 7, 5);
            if (type == 2 || type == 3) {
                t.type = u8(type);
            } else {
                t.src = u8(row);
                t.proj = bits(g, 1, 1);
                t.abc1 = bits(g, 2, 1);
                for (int i = 0; i < s_load->texInCount; i++)
                    if (row >= 5 && s_load->texIn[i] == row - 5) t.in = u8(i);
                const u32 m = matrixRow(coord);
                const bool perVertex = L.texIdx[u] != 0xFF;
                if (perVertex) k.texMtxIdx |= u8(1u << u);
                if (row == 1) k.normal = true;
                if (s_xr[0x12].u & 1) {
                    const u32 pr = s_xr[0x50 + coord].u & 63;
                    t.post = pr != 61;
                }
                if (m == 60 && !perVertex && !t.post && !t.proj && row >= 5) t.type = 4;
            }
            if (s_rc->unit[u].shadow == kFarShadow) {
                k.shadow |= u8(1u << u);
                k.depth[u].src = kVpFar;
            } else if (const u32 z = s_rc->unit[u].shadow) {
                const u32 zg = s_xr[0x40 + z - 1].u, zr = bits(zg, 7, 5);
                k.shadow |= u8(1u << u);
                k.depth[u].src = u8(zr);
                for (int i = 0; i < s_load->texInCount; i++)
                    if (zr >= 5 && s_load->texIn[i] == zr - 5) k.depth[u].in = u8(i);
                k.depth[u].proj = bits(zg, 1, 1);
                k.depth[u].post = s_xr[0x12].u & 1 && (s_xr[0x50 + z - 1].u & 63) != 61;
                static bool logged = false;
                if (!logged && (bits(zg, 4, 3) || (s_sizer.vcdLo >> z & 1)))
                    logged = true, logf("gfx", "shadow depth from an unusual coordinate: texgen %X, post %X", zg, s_xr[0x50 + z - 1].u);
            }
        }
        bindTextures(k);  // (whether a result is scaled depends on the texture)
        if (!s_vp || memcmp(&s_vp->key, &k, sizeof k)) {
            s_vp = findVp(k);
            uploadVp(s_vp);
        } else if (s_vp->at < 0) {
            uploadVp(s_vp);
        }
        s_dirty |= kDMisc;
        s_dirty &= ~(kDVp | kDTex);
    }
}

Tex s_boundCopy[4];
struct Bound {
    u32 regs[5];
    bool operator==(const Bound& b) const { return sameWords(regs, b.regs); }
};
Bound s_bound[4];  // the registers the units' textures were bound for; the first is ~0 when they have to be again
void unbind() {
    s_lookSet = nullptr;
    for (Bound& b : s_bound) b.regs[0] = ~0u;
}
u32 s_hole[4];  // the units' Tex::hole

// The textures of the units, and what of them the vertex program has to know
// (look: only whether that is still what k says; then it is false if not)
bool bindTextures(VpKey& k, bool look) {
    bool same = true;
    const auto scaled = [&](u32 u, bool now) {
        now |= k.unit[u].type == 4;
        if (!look) k.unit[u].scaled = now;
        else same &= k.unit[u].scaled == now;
    };
    for (u32 u = 0; u < s_rc->units; u++) {
        const u32 m = s_rc->unit[u].map, base = m < 4 ? 0x80 + m : 0xA0 + m - 4;
        const u32 mode0 = s_bp[base], mode1 = s_bp[base + 4];
        const Bound now{{mode0, mode1, s_bp[base + 8], s_bp[base + 20], s_bp[base + 24]}};
        if (now == s_bound[u]) {
            scaled(u, s_boundCopy[u].scaled);
            continue;
        }
        s_bound[u] = now;
        const u32 minF = bits(mode0, 5, 3);
        const bool mips = minF & 3 && bits(mode1, 8, 8) > 0;
        const u32 levels = mips ? (bits(mode1, 8, 8) + 15) / 16 + 1 : 1;
        const Tex* t = texGet(s_bp[base + 8], s_bp[base + 20], s_bp[base + 24], levels);
        if (!t) t = texWhite();  // (a stage that reads a disabled texture stops XEMU)
        u32* p = reserve(24);
        const u32 at = 64 * u;
        if (!t) {
            s_boundCopy[u] = Tex{};
            p = put(p, NV097_SET_TEXTURE_CONTROL0 + at, 0);
            commit(p);
            continue;
        }
        if (t->su != s_boundCopy[u].su || t->sv != s_boundCopy[u].sv) s_dirty |= kDMisc;
        s_boundCopy[u] = *t;
        if (t->hole && t->hole != s_hole[u]) s_hole[u] = t->hole, s_dirty |= kDTevConst;
        scaled(u, t->scaled);
        static const u8 wrapOf[4] = {3, 1, 2, 3};
        u32 ws = wrapOf[mode0 & 3], wt = wrapOf[(mode0 >> 2) & 3];
        if (t->linear) ws = wt = 3;
        static const u8 minOf[8] = {1, 3, 5, 1, 2, 4, 6, 2};
        const u32 mn = t->levels > 1 ? minOf[minF] : (minF >= 4 ? 2 : 1), mg = (mode0 & 0x10) ? 2 : 1;
        const s32 bias = s8(bits(mode0, 9, 8));  // 1/32 levels
        *p++ = R2_M(NV097_SET_TEXTURE_OFFSET + at, 2);
        *p++ = t->offset;
        *p++ = t->format;
        *p++ = R2_M(NV097_SET_TEXTURE_ADDRESS + at, 4);
        *p++ = ws | (wt << 8) | (3u << 16);
        *p++ = NV097_SET_TEXTURE_CONTROL0_ENABLE | (u32(t->levels > 1 ? (t->levels - 1) << 8 : 0) << 6);
        *p++ = t->pitchReg ? t->pitchReg : 64u << 16;  // (a swizzled texture has none, but the GPU refuses 0)
        *p++ = (u32(bias * 8) & 0x1FFF) | 0x2000 | (mn << 16) | (mg << 24);
        *p++ = R2_M(NV097_SET_TEXTURE_IMAGE_RECT + at, 2);
        *p++ = t->rect;
        *p++ = t->palette;
        commit(p);
    }
    return same;
}

void flushMatrices() {
    // runs of changed rows, no more than eight a method; bits [at, 32) of one word
    const auto runs = [](u32 dirty, auto send) {
        while (dirty) {
            const u32 at = u32(__builtin_ctz(dirty)), rest = ~(dirty >> at);
            const u32 n = std::min(8u, rest ? u32(__builtin_ctz(rest)) : 32u);
            send(at, n);
            dirty &= ~(((1u << n) - 1) << at);
        }
    };
    for (u32 w = 0; w < 2; w++) {
        runs(s_mtxDirty[w], [&](u32 at, u32 n) {
            u32* p = reserve(3 + 4 * n);
            p = constants(p, kCMtx + 32 * w + at, n);
            const Word* from = &s_xf[4 * (32 * w + at)];
            for (u32 i = 0; i < 4 * n; i++) p[i] = from[i].u;
            commit(p + 4 * n);
        });
        s_mtxDirty[w] = 0;
    }
    runs(s_nrmDirty, [&](u32 at, u32 n) {
        u32* p = reserve(3 + 4 * n);
        p = constants(p, kCNrm + at, n);
        const Word* from = &s_xf[0x400 + 3 * at];
        for (; n; n--, p += 4, from += 3) p[0] = from[0].u, p[1] = from[1].u, p[2] = from[2].u, p[3] = 0;
        commit(p);
    });
    s_nrmDirty = 0;
}

float fogFloat(u32 v) {  // 1.8.11
    Word w;
    w.u = (bits(v, 19, 1) << 31) | (bits(v, 11, 8) << 23) | (bits(v, 0, 11) << 12);
    return w.f;
}

void tevConstants() {  // the combiners' factors
    const auto part = [](u32 v, int at) { return u32(std::clamp(s32(v << (21 - at)) >> 21, 0, 255)); };  // 11 bits, signed
    // (value + 1) / 2 of a value in -1..1
    const auto half = [](u32 v, int at) { return u32((std::clamp(s32(v << (21 - at)) >> 21, -255, 255) + 256) >> 1); };
    const auto rgbOf = [&](u32 f) -> u32 {
        if (f >= kFacHole) return s_hole[f - kFacHole];
        if (f >= kFacSigned) {
            const u32* c = s_tevReg[f - kFacSigned];
            return (half(c[0], 0) << 16) | (half(c[1], 12) << 8) | half(c[1], 0);
        }
        if (f >= kFacKonst) {
            const u32 sel = f - kFacKonst;
            if (sel < 8) return (255 * (8 - sel) / 8) * 0x010101u;
            if (sel < 12) return 0;
            const u32 *c = s_konst[sel & 3], r = c[0] & 255, a = bits(c[0], 12, 8), g = bits(c[1], 12, 8), b = c[1] & 255;
            switch (sel >> 2) {
            case 3: return (r << 16) | (g << 8) | b;
            case 4: return r * 0x010101u;
            case 5: return g * 0x010101u;
            case 6: return b * 0x010101u;
            default: return a * 0x010101u;
            }
        }
        if (!f) return 0;
        const u32* c = s_tevReg[f - kFacReg];
        return (part(c[0], 0) << 16) | (part(c[1], 12) << 8) | part(c[1], 0);
    };
    const auto alphaOf = [&](u32 f) -> u32 {
        if (f >= kFacSigned) return half(s_tevReg[f - kFacSigned][0], 12);
        if (f >= kFacKonst) return rgbOf(f) & 255;  // (a color constant's selectors repeat one component)
        return f ? part(s_tevReg[f - kFacReg][0], 12) : 0;
    };
    const u32 n = s_rc->count;
    u32* p = reserve(18);
    for (int k = 0; k < 2; k++) {
        *p++ = R2_M(k ? NV097_SET_COMBINER_FACTOR1 : NV097_SET_COMBINER_FACTOR0, n);
        for (u32 i = 0; i < n; i++) *p++ = (alphaOf(s_rc->fac[i][k].a) << 24) | rgbOf(s_rc->fac[i][k].rgb);
    }
    commit(p);
}

u32 s_zControl = 1;

void flushAll();
void flushState() {
    if (!(s_dirty & ~(kDMtx | kDTevConst)) && !s_lightNew && (s_load->normal || !s_vp->key.normal)) {  // (most often)
        if (s_load->normal) s_setNormal = ~0u;
        if (s_dirty & kDMtx) flushMatrices();
        if (s_dirty & kDTevConst) tevConstants(), s_lookSet = nullptr;
        s_dirty = 0;
        return;
    }
    flushAll();
}
void flushAll() {
    if (!s_look) s_lookSet = nullptr;
    selectPrograms();
    if (s_load->normal) s_setNormal = ~0u;
    else if (s_vp->key.normal && s_lastNormal != s_setNormal) {
        s_setNormal = s_lastNormal;
        const auto part = [](int at, int n) { return float(s32(s_lastNormal << (32 - at - n)) >> (32 - n)) / float((1 << (n - 1)) - 1); };
        u32* p = reserve(5);
        *p++ = R2_M(NV097_SET_VERTEX_DATA4F_M + 16 * 2, 4);
        p = putf(putf(putf(putf(p, part(0, 11)), part(11, 11)), part(22, 10)), 1.f);
        commit(p);
    }
    const u32 d = s_dirty;
    if (d & kDMtx) flushMatrices();
    if (d & kDProj) {
        const float *pr = &s_xr[0x20].f, *vp = &s_xr[0x1A].f;
        float m[4][4] = {};
        const bool ortho = s_xr[0x26].u & 1;
        m[0][0] = pr[0];
        m[1][1] = pr[2];
        m[2][2] = pr[4], m[2][3] = pr[5];
        if (ortho) m[0][3] = pr[1], m[1][3] = pr[3], m[3][3] = 1.f;
        else m[0][2] = pr[1], m[1][2] = pr[3], m[3][2] = -1.f;
        if (s_wide) {
            m[0][0] *= s_widening.x, m[0][3] *= s_widening.x, m[0][2] *= s_widening.x * s_widening.offset;
            for (int c = 0; c < 4; c++) m[0][c] += s_widening.add * m[3][c];
        }
        // to pixels: x' = x scale + w origin
        const float s[3] = {vp[0] * s_scaleX, vp[1] * s_scaleY, vp[2]};
        const float o[3] = {(vp[3] - s_bias) * s_scaleX, (vp[4] - s_bias + s_shiftY) * s_scaleY, vp[5]};
        u32* p = reserve(5 + 16 + 7);
        // The near and far planes clip; but a viewport deeper than the depth buffer (the front
        // end's film) saturates on the GameCube, so there depth is clamped instead
        const u32 z = vp[5] > 16777216.f || vp[5] - vp[2] < -1.f ? 0x10 : 1;
        if (z != s_zControl) p = put(p, NV097_SET_ZMIN_MAX_CONTROL, s_zControl = z);
        p = constants(p, kCProj, 4);
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) m[r][c] *= s[r];
        float oz = o[2];
        if (s_bp[0] & 0x80000) {
            for (int c = 0; c < 4; c++) m[2][c] = s_plane[0] * m[0][c] + s_plane[1] * m[1][c];
            oz = s_plane[0] * o[0] + s_plane[1] * o[1] + s_plane[2];
        }
        if (z == 1) {
            // The GPU throws out what a rounding puts just outside the planes (a menu drawn right on
            // the near one; XEMU keeps it): all depths go a little inward, 2 of 16.7 million at the planes
            constexpr float kIn = 1.f - 4.f / 16777215.f;
            for (float& f : m[2]) f *= kIn;
            oz = oz * kIn + 2.f;
        }
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) p = putf(p, m[r][c]);
        for (int c = 0; c < 4; c++) p = putf(p, m[3][c]);
        p = constants(p, kCScreen, 1);
        p = putf(putf(putf(putf(p, o[0]), o[1]), oz), 0.f);
        commit(p);
        s_dirty |= kDFog;
    }
    if (d & kDMisc) {
        u32* p = reserve(3 + 4 + 3 + 4 + 3 + 16);
        p = constants(p, kCMisc, 1);
        p = putf(p, s_load->posScale);
        p = putf(p, float(s_xr[0x18].u & 63));
        p = putf(p, 1.f);
        p = putf(p, 1.f);
        p = constants(p, kCTexIn, 1);
        for (float f : s_load->texScale) p = putf(p, f);
        if (s_rc->units) {
            p = constants(p, kCUnit, s_rc->units);
            for (u32 u = 0; u < s_rc->units; u++) {
                const VpKey::Unit& t = s_vp->key.unit[u];
                const float in = t.type == 4 ? s_load->texScale[t.in] : 1.f;
                p = putf(p, s_boundCopy[u].su * in);
                p = putf(p, s_boundCopy[u].sv * in);
                p = putf(p, float(matrixRow(s_rc->unit[u].coord)));
                p = putf(p, 1.f);
            }
        }
        commit(p);
        for (u32 u = 0; u < s_rc->units; u++) {
            if (s_vp->key.unit[u].post || s_vp->key.depth[u].post) s_dirty |= kDPost;
            if (const u32 z = s_rc->unit[u].shadow) {
                p = reserve(7);
                p = constants(p, kCShadow + u, 1);
                p = putf(p, z == kFarShadow ? 0.f : float(matrixRow(z - 1)));
                p = putf(p, 65536.f);
                p = putf(p, 65279.5f);  // (kFarShadow: just before the last of 256 steps)
                p = putf(p, 0.f);
                commit(p);
            }
        }
    }
    if (s_dirty & kDPost) {
        for (u32 u = 0; u < s_rc->units; u++) {
            if (s_vp->key.depth[u].post) {
                const u32 row = s_xr[0x50 + s_rc->unit[u].shadow - 1].u & 63;
                u32* p = reserve(3 + 8);
                p = constants(p, kCShadowPost + 2 * u, 2);
                for (u32 r = 0; r < 3; r += 2, p += 4) memcpy(p, &s_xf[0x500 + 4 * ((row + r) & 63)], 16);
                commit(p);
            }
            if (!s_vp->key.unit[u].post) continue;
            const u32 row = s_xr[0x50 + s_rc->unit[u].coord].u & 63;
            u32* p = reserve(3 + 12);
            p = constants(p, kCPost + 3 * u, 3);
            for (u32 r = 0; r < 3; r++, p += 4) memcpy(p, &s_xf[0x500 + 4 * ((row + r) & 63)], 16);
            commit(p);
        }
    }
    if (d & kDChan) {
        u32* p = reserve(3 + 16);
        p = constants(p, kCMat, 4);
        for (const u32 reg : {0x0C, 0x0D, 0x0A, 0x0B}) {
            const u32 c = s_xr[reg].u;
            for (int sh = 24; sh >= 0; sh -= 8) p = putf(p, float((c >> sh) & 255) * (1.f / 255.f));
        }
        commit(p);
    }
    if (d & kDLight) {
        for (; s_lightSend; s_lightSend &= s_lightSend - 1) {
            const u32 l = u32(__builtin_ctz(s_lightSend));
            const Word* w = &s_xf[0x600 + 16 * l];
            u32* p = reserve(3 + 20);
            p = constants(p, kCLight + 5 * l, 5);
            p = putf(p, w[10].f), p = putf(p, w[11].f), p = putf(p, w[12].f), p = putf(p, 1.f);
            p = putf(p, w[13].f), p = putf(p, w[14].f), p = putf(p, w[15].f), p = putf(p, 0.f);
            for (int sh = 24; sh >= 0; sh -= 8) p = putf(p, float((w[3].u >> sh) & 255) * (1.f / 255.f));
            p = putf(p, w[4].f), p = putf(p, w[5].f), p = putf(p, w[6].f), p = putf(p, 0.f);
            p = putf(p, w[7].f), p = putf(p, w[8].f), p = putf(p, w[9].f), p = putf(p, 0.f);
            commit(p);
        }
    }
    if (s_dirty & kDFog) {
        const u32 type = bits(s_bp[0xF1], 21, 3);
        u32* p = reserve(24);
        p = put(p, NV097_SET_FOG_ENABLE, type != 0);
        if (type) {
            // GX: depth a / (b - z) - c for perspective, a z - c for orthographic views, from the
            // screen's depth. With w = -z in eye space and the projection's p4, p5 that is a line
            // in w (perspective): z = far (1) at p4..; worked out at w and 2 w.
            const u32 shift = s_bp[0xF0] & 31;
            const bool orthoFog = bits(s_bp[0xF1], 20, 1);
            const float a = fogFloat(s_bp[0xEE]), c = fogFloat(s_bp[0xF1]);
            const float b = float(s_bp[0xEF] & 0xFFFFFF) / 8388638.f * std::ldexp(1.f, int(shift) - 1);
            const float *pr = &s_xr[0x20].f, *vp = &s_xr[0x1A].f;
            float k = 0.f, o = 0.f;
            if (!orthoFog && !(s_xr[0x26].u & 1)) {
                // z(w) / 2^24 = (vp5 - vp2 p4 + vp2 p5 / w) / 2^24
                const float sc = 1.f / 16777216.f, A = std::ldexp(a, int(shift));
                const auto at = [&](float w) {
                    const float z = (vp[5] - vp[2] * pr[4] + vp[2] * pr[5] / w) * sc, den = b - z;
                    return den > 1e-9f ? A / den : 1.f;
                };
                const float zn = pr[4] != 0.f || pr[5] != 0.f ? std::fabs(pr[5] / (pr[4] + 1.f)) : 1.f;  // the near distance
                const float w1 = std::max(1e-3f, zn) * 4.f, w2 = w1 * 16.f, f1 = at(w1), f2 = at(w2);
                k = (f2 - f1) / (w2 - w1);
                o = f1 - k * w1;
            }
            const u32 col = s_bp[0xF2];
            p = put(p, NV097_SET_FOG_COLOR, 0xFF000000u | bits(col, 16, 8) | (bits(col, 8, 8) << 8) | (bits(col, 0, 8) << 16));
            // types: 2 linear, 4 exp, 5 exp2, 6 reverse exp, 7 reverse exp2 (these two as linear)
            p = put(p, NV097_SET_FOG_MODE, type == 4 ? NV097_SET_FOG_MODE_V_EXP : type == 5 ? NV097_SET_FOG_MODE_V_EXP2 : NV097_SET_FOG_MODE_V_LINEAR);
            *p++ = R2_M(NV097_SET_FOG_PARAMS, 3);
            p = putf(p, type == 4 || type == 5 ? 1.5f : 2.f);
            p = putf(p, type == 4 || type == 5 ? -0.5f : -1.f);
            p = putf(p, 0.f);
            p = constants(p, kCFog, 1);
            p = putf(p, k), p = putf(p, o - c), p = putf(p, 0.f), p = putf(p, 0.f);
        }
        commit(p);
    }
    if (d & kDTevConst) tevConstants();
    if (d & kDPixel) {
        u32* p = reserve(48);
        // depth
        const u32 z = s_bp[0x40];
        const bool zOn = z & 1, byAlpha = s_part == kMask || (s_bp[0x41] & 1), over = s_pass && !(byAlpha && s_pass == 1);  // over: a later pass on the first one's surface
        p = put(p, NV097_SET_DEPTH_TEST_ENABLE, zOn);
        p = put(p, NV097_SET_DEPTH_FUNC, over && (!byAlpha || z & 0x10) ? 0x202 : 0x200 + bits(z, 1, 3));
        p = put(p, NV097_SET_DEPTH_MASK, zOn && (z & 0x10) && !over && s_part != kMask);
        // blending
        const u32 b = s_bp[0x41];
        const bool hasAlpha = (s_bp[0x43] & 7) == 1;
        const bool subtract = b & 0x800, blend = (b & 1 || over) && s_part != kMask, logic = !blend && !subtract && (b & 2);
        static const u16 src[8] = {0, 1, 0x306, 0x307, 0x302, 0x303, 0x304, 0x305};
        static const u16 dst[8] = {0, 1, 0x300, 0x301, 0x302, 0x303, 0x304, 0x305};
        u32 sf = src[bits(b, 8, 3)], df = dst[bits(b, 5, 3)];
        if (!hasAlpha) {  // no alpha in the EFB: it reads 1
            if (sf == 0x304) sf = 1;
            if (sf == 0x305) sf = 0;
            if (df == 0x304) df = 1;
            if (df == 0x305) df = 0;
        }
        if (subtract) sf = df = 1;
        if (s_pass && !over && s_part != kOver && !(s_part == kGlow && s_pass == 1)) {  // through the alpha that kMask left
            for (u32* f : {&sf, &df})
                if (*f == 0x302 || *f == 0x303) *f += 2;
        }
        if (over) {  // over what the first pass left: times this one, or mixed with it
            if (s_part == kHaze) sf = 0x302, df = 0x303;
            else if (s_part == kMist) sf = 0x303, df = 0x302;
            else if (s_part == kGlow) sf = byAlpha && sf != 1 ? sf + 2 : 1, df = 1;
            else sf = 0x306, df = 0;
        }
        p = put(p, NV097_SET_BLEND_ENABLE, blend || subtract);
        if (blend || subtract) {
            *p++ = R2_M(NV097_SET_BLEND_FUNC_SFACTOR, 2);
            *p++ = sf;
            *p++ = df;
            p = put(p, NV097_SET_BLEND_EQUATION, subtract ? NV097_SET_BLEND_EQUATION_V_FUNC_REVERSE_SUBTRACT : NV097_SET_BLEND_EQUATION_V_FUNC_ADD);
        }
        *p++ = R2_M(NV097_SET_LOGIC_OP_ENABLE, 2);
        *p++ = logic;
        *p++ = 0x1500 + bits(b, 12, 4);
        if (s_part == kMask) p = put(p, NV097_SET_COLOR_MASK, 0x01000000);
        else p = put(p, NV097_SET_COLOR_MASK, (b & 8 ? 0x00010101u : 0) | (b & 0x10 && hasAlpha && !over ? 0x01000000u : 0));
        // alpha test: one comparison here, two in GX
        const u32 ac = s_bp[0xF3];
        u32 f0 = bits(ac, 16, 3), f1 = bits(ac, 19, 3), r0 = ac & 255, r1 = bits(ac, 8, 8);
        const u32 op = bits(ac, 22, 2);
        if (op == 0 ? f0 == 7 : f0 == 0) f0 = f1, r0 = r1;
        else if (op == 1 && f1 == 7) f0 = 7;
        else if (op == 0 && f1 == 0) f0 = 0;
        p = put(p, NV097_SET_ALPHA_TEST_ENABLE, f0 != 7 && !s_pass);
        *p++ = R2_M(NV097_SET_ALPHA_FUNC, 2);
        *p++ = 0x200 + f0;
        *p++ = r0;
        // culling (the hardware's field has front and back the other way round)
        const u32 cull = bits(s_bp[0], 14, 2);
        p = put(p, NV097_SET_CULL_FACE_ENABLE, cull != 0);
        if (cull) p = put(p, NV097_SET_CULL_FACE, cull == 1 ? NV097_SET_CULL_FACE_V_BACK : cull == 2 ? NV097_SET_CULL_FACE_V_FRONT : NV097_SET_CULL_FACE_V_FRONT_AND_BACK);
        commit(p);
    }
    if (d & kDScissor) {
        const u32 s0 = s_bp[0x20], s1 = s_bp[0x21];
        const int x0 = int(bits(s0, 12, 11)) - s_bias, y0 = int(bits(s0, 0, 11)) - s_bias;
        const int x1 = int(bits(s1, 12, 11)) - s_bias + 1, y1 = int(bits(s1, 0, 11)) - s_bias + 1;
        int l = std::clamp(int(x0 * s_scaleX), 0, s_width), r = std::clamp(int(x1 * s_scaleX), 0, s_width);
        if (s_wide && !s_toTexture && x1 - x0 < 600 && r > l) {
            const float mid = float(l + r) / float(s_width) - 1.f;
            const float add = !s_hudSides ? 0.f : mid > 0.45f ? 1.f - 1.f / kWide : mid < -0.45f ? 1.f / kWide - 1.f : 0.f;
            const auto to = [&](int x) { return ((float(x) * 2.f / float(s_width) - 1.f) / kWide + add + 1.f) * 0.5f * float(s_width); };
            l = std::clamp(int(to(l)), 0, s_width), r = std::clamp(int(to(r) + 0.99f), 0, s_width);
        }
        int t = std::clamp(int((y0 + s_shiftY) * s_scaleY), 0, s_height), b = std::clamp(int((y1 + s_shiftY) * s_scaleY), 0, s_height);
        if (s_doneBottom > s_doneTop) {  // rows a finished pass holds stay as they are
            if (t >= s_doneTop && t < s_doneBottom) t = s_doneBottom;
            if (b > s_doneTop && b <= s_doneBottom) b = s_doneTop;
        }
        if (r <= l || b <= t) l = t = 0, r = b = 0;
        s_clipTop = t, s_clipBottom = b;
        u32* p = reserve(18);
        const u32 h = r ? (u32(r - 1) << 16) | l : 0, v = b ? (u32(b - 1) << 16) | t : 0;
        *p++ = R2_M(NV097_SET_WINDOW_CLIP_HORIZONTAL, 8);
        for (int i = 0; i < 8; i++) *p++ = h;
        *p++ = R2_M(NV097_SET_WINDOW_CLIP_VERTICAL, 8);
        for (int i = 0; i < 8; i++) *p++ = v;
        commit(p);
    }
    if (d & kDLine) {
        const u32 v = s_bp[0x22];
        u32* p = reserve(4);
        p = put(p, NV097_SET_LINE_WIDTH, std::max(4u, u32(float(v & 255) * (8.f / 6.f) * s_scaleY)));
        p = put(p, NV097_SET_POINT_SIZE, std::max(4u, u32(float(bits(v, 8, 8)) * (8.f / 6.f) * s_scaleY)));
        commit(p);
    }
    static u32 holeGen = 0;  // (a texture just converted: the next draw's combiners know about it)
    s_dirty = holeGen != g_texHoleGen ? kDTev : 0;
    if (s_look) s_lookLater |= s_dirty, s_dirty = 0;
    s_tevTex |= s_dirty != 0;
    holeGen = g_texHoleGen;
}

void toPass(int i) {
    if (s_pass == i) return;
    endBatch();
    s_pass = i;
    s_dirty |= kDPass | kDPixel;
}

// --- surfaces of several passes, a run of draws at a time ----------------------------------------
// The ground is thousands of small pieces with textures and matrices of their own, but the same
// combiners, each drawn two or three times. Changing the combiners, the vertex program and the
// pixel state for every pass of every piece costs far more than the pieces. So for draws in a row
// that differ in nothing else, the first pass goes out at once, and what the later passes need is
// kept, for all of them together after the last. (Later passes draw only where the depth is equal,
// so what lies on top stays right.)
// Kept commands into the ring, whole methods at a time (the ring may end in between, with a jump)
u32 s_listWordsSent = 0;
void sendList(const u32* w, u32 count) {
    s_listWordsSent += count;
    while (count) {
        u32 n = count;
        if (n > 8192)
            for (n = 0; n < 4096;) n += 1 + (w[n] >> 18 & 0x7FF);
        u32* p = r2gpu_reserve(n);
        simd::copyOut(p, w, n);
        r2gpu_commit(p + n);
        w += n, count -= n;
    }
}
struct Commands {
    const u32* w;
    u32 count;
};
constexpr u32 kRunLists = 64;
constexpr u32 kRunBits = kDMtx | kDTex | kDTevConst, kRunWords = 6144, kRunDraw = 1536;  // kRunDraw: words of the longest draw taken into a run
struct RunPass {
    RcProgram* rc;
    VpProgram* vp;
    u16 part;
    Tex copy[4];
    Bound bound[4];
    u32 hole[4];
    u32* words;  // what is kept
    u32 count;
    struct {
        u32 at, words;   // a display list's commands come there
        const u32* cmd;  // (they stay while the frame that draws them lasts)
    } lists[kRunLists];
    u32 listCount;
};
RunPass s_run[4];
int s_runPasses = 0;
u32 s_runKept[3][kRunWords];
u32 s_runMtx[2] = {}, s_runNrm = 0;  // the matrix rows such draws change

void toRunPass(int i) {
    RunPass& r = s_run[i];
    s_pass = i, s_rc = r.rc, s_vp = r.vp, s_part = r.part;
    memcpy(s_boundCopy, r.copy, sizeof s_boundCopy);
    memcpy(s_bound, r.bound, sizeof s_bound);
    memcpy(s_hole, r.hole, sizeof s_hole);
}
void keepRunPass(int i) {
    RunPass& r = s_run[i];
    r.rc = s_rc, r.vp = s_vp, r.part = s_part;
    memcpy(r.copy, s_boundCopy, sizeof s_boundCopy);
    memcpy(r.bound, s_bound, sizeof s_bound);
    memcpy(r.hole, s_hole, sizeof s_hole);
}
constexpr u32 kRunOver = kDPass | kDPixel | kDVp | kDTex | kDTevConst | kDMisc;

void runEnd() {
    if (!s_running) return;
    s_running = false;
    for (int i = 1; i < s_runPasses; i++) {
        const RunPass& r = s_run[i];
        u32 at = 0;
        for (u32 k = 0; k <= r.listCount; k++) {
            const u32 n = (k < r.listCount ? r.lists[k].at : r.count) - at;
            u32* p = r2gpu_reserve(n);
            memcpy(p, r.words + at, 4 * n);
            r2gpu_commit(p + n);
            at += n;
            if (k < r.listCount) sendList(r.lists[k].cmd, r.lists[k].words);
        }
    }
    s_capture = nullptr;
    toRunPass(s_runPasses - 1);  // (what the GPU is left with)
    s_dirty |= kRunOver;
}

// After a flush for the first pass: whether the draws from here on go in a run
bool runStart() {
    if (s_passes < 2 || s_passes > 4 || s_dirty || s_load->texIdxUsed || !drawsPlain() || (s_bp[0x40] & 0x11) != 0x11) return false;
    const u32 loader = s_load->id;
    bool packed = false;
again:
    keepRunPass(0);
    bool good = true;
    int i = 1;
    for (; i < s_passes && good; i++) {
        RunPass& r = s_run[i];
        r.words = s_capture = s_runKept[i - 1];
        s_pass = i;
        s_dirty = kDPass | kDPixel;
        flushState();
        s_dirty = 0;
        // the matrices as they are now: the pieces to come change them before this is drawn
        const auto rows = [&](u32 mask, u32 to, const Word* from, u32 step) {
            for (; mask; mask &= mask - 1) {
                const u32 at = u32(__builtin_ctz(mask));
                u32* p = constants(s_capture, to + at, 1);
                p[3] = 0;
                for (u32 k = 0; k < step; k++) p[k] = from[step * at + k].u;
                s_capture = p + 4;
            }
        };
        rows(s_runMtx[0], kCMtx, s_xf, 4), rows(s_runMtx[1], kCMtx + 32, s_xf + 128, 4), rows(s_runNrm, kCNrm, s_xf + 0x400, 3);
        r.count = u32(s_capture - r.words);
        r.listCount = 0;
        keepRunPass(i);
        good = s_load->id == loader && s_pass == i;
    }
    s_capture = nullptr;
    // the vertex programs have to be in the GPU's memory all at once
    bool there = true;
    u32 slots = 0;
    for (int k = 0; k < i; k++) there &= s_run[k].vp->at >= 0, slots += s_run[k].vp->length;
    if (good && !there && !packed && slots <= u32(kVpSlots)) {
        for (int k = 0; k < s_vps.count; k++) s_vps.list[k]->at = -1;
        s_vpNext = 0;
        for (int k = 0; k < i; k++) loadVp(s_run[k].vp);
        toRunPass(0);
        uploadVp(s_vp);
        packed = true;
        goto again;
    }
    good &= there;
    if (!good) {  // nothing of it was sent but programs
        toRunPass(0);
        s_rc = nullptr, s_vp = nullptr;
        unbind();
        memset(s_lastFormat, 0xFF, sizeof s_lastFormat);
        s_dirty = kDTev | kDFormat | kRunOver;
        flushState();
        return false;
    }
    toRunPass(0);
    s_runPasses = s_passes;
    s_running = true;
    return true;
}

// Adds a draw (the commands for it, the same in every pass) with the state changed since the last
// one. false: it has to be drawn the other way, the run is over.
bool runDraw(const u32* words, u32 count, u32 verts, const Commands* list = nullptr) {
    static u32 shared[3 * 96 + 4 * 96], own[4][128];
    u32 sharedCount = 0, ownCount[4] = {};
    const u32 d = s_dirty;
    if (d) {
        if (d & kDMtx) {
            if ((s_mtxDirty[0] & ~s_runMtx[0]) | (s_mtxDirty[1] & ~s_runMtx[1]) | (s_nrmDirty & ~s_runNrm)) {
                s_runMtx[0] |= s_mtxDirty[0], s_runMtx[1] |= s_mtxDirty[1], s_runNrm |= s_nrmDirty;
                runEnd();
                return false;
            }
        }
        for (int i = 0; i < s_runPasses; i++) {
            toRunPass(i);
            s_capture = own[i];
            s_dirty = 0;
            if (d & kDTex) {
                bool same = bindTextures(s_vp->key, true) && s_running;
                for (u32 u = 0; u < s_rc->units && same; u++) same = s_boundCopy[u].su == s_run[i].copy[u].su && s_boundCopy[u].sv == s_run[i].copy[u].sv;
                if (!same) {
                    s_capture = nullptr;
                    s_dirty = d;
                    if (s_running) runEnd();
                    toRunPass(s_runPasses - 1);
                    unbind();
                    s_dirty |= kRunOver;
                    return false;
                }
            }
            if ((d | s_dirty) & kDTevConst) tevConstants();
            ownCount[i] = u32(s_capture - own[i]);
            keepRunPass(i);
        }
        toRunPass(0);
        if (d & kDMtx) {
            s_capture = shared;
            flushMatrices();
            sharedCount = u32(s_capture - shared);
        }
        s_capture = nullptr;
        s_dirty = 0;
    }
    const auto add = [&](u32* p, int i) {
        memcpy(p, shared, 4 * sharedCount), p += sharedCount;
        memcpy(p, own[i], 4 * ownCount[i]), p += ownCount[i];
        memcpy(p, words, 4 * count);
        return p + count;
    };
    r2gpu_commit(add(r2gpu_reserve(sharedCount + ownCount[0] + count), 0));
    if (list) sendList(list->w, list->count);
    for (int i = 0; i < s_runPasses; i++) s_vertWork += verts * s_run[i].vp->length;
    bool full = false;
    for (int i = 1; i < s_runPasses; i++) {
        RunPass& r = s_run[i];
        r.count = u32(add(r.words + r.count, i) - r.words);
        if (list) {
            r.lists[r.listCount++] = {r.count, list->count, list->w};
            full |= r.listCount == kRunLists;
        }
        full |= r.count > kRunWords - (sizeof shared + sizeof own[0]) / 4 - kRunDraw;
    }
    if (full) runEnd();
    return true;
}

// --- depth from a reference triangle --------------------------------------------------------------
// GenMode bit 19 (zfreeze): primitives get the depth of the plane of the last triangle drawn
// without it, not their own. The game draws its skies so, after the ground: the reference is a
// triangle at the far end drawn with everything culled, the only draws looked at here.
bool s_lastCulled = false;                  // the draw before was such a triangle

// a vertex of a draw command as the camera sees it
void eyePosition(const u8* s, u32 vat, float e[3]) {
    const u32 lo = s_sizer.vcdLo, A = s_sizer.vatA[vat], mode = (lo >> 9) & 3;
    const u32 f = (A >> 1) & 7, comps = A & 1 ? 3 : 2;
    const float k = 1.f / float(1u << ((A >> 4) & 31));
    const u32 row = lo & 1 ? s[0] & 63 : s_xr[0x18].u & 63;
    s += __builtin_popcount(lo & 0x1FF);
    if (mode > 1) s = physPtr(s_cp[0xA0] & 0x03FFFFFF, 1) + (mode == 2 ? s[0] : (s[0] << 8) | s[1]) * (s_cp[0xB0] & 0xFF);
    float in[3] = {};
    for (u32 i = 0; i < comps; i++) {
        Word w;
        switch (f) {
        case 0: in[i] = float(s[i]) * k; break;
        case 1: in[i] = float(s8(s[i])) * k; break;
        case 2: in[i] = float(u16(bes16(s + 2 * i))) * k; break;
        case 3: in[i] = float(bes16(s + 2 * i)) * k; break;
        default: w.u = __builtin_bswap32(load32(s + 4 * i)), in[i] = w.f;
        }
    }
    for (u32 r = 0; r < 3; r++) {
        const Word* m = &s_xf[4 * ((row + r) & 63)];
        e[r] = m[0].f * in[0] + m[1].f * in[1] + m[2].f * in[2] + m[3].f;
    }
}

// How a draw goes on the wide screen (the PC port's Aurora does the same: its patches 0009, 0010
// and 0015). Asked when the state changed: the letters of a text move as one.
void widen(const u8* p, u32 size, u32 vat, u32 n) {
    Widening w;
    const float *pr = &s_xr[0x20].f, *vp = &s_xr[0x1A].f;
    constexpr float kIn = 1.f / kWide;
    if (s_toTexture) {
    } else if (std::fabs(vp[0]) < 300.f) {  // a small view: its place moves with its shape
        const float mid = (vp[3] - float(s_bias)) / 320.f - 1.f;
        const float side = !s_hudSides ? 0.f : mid > 0.45f ? 1.f - kIn : mid < -0.45f ? kIn - 1.f : 0.f;
        w.x = kIn;
        w.add = ((mid * kIn + side) - mid) * 320.f / std::max(1.f, std::fabs(vp[0]));
    } else if (!(s_xr[0x26].u & 1)) {
        const float aspect = pr[0] != 0.f ? std::fabs(pr[2] / pr[0]) : 0.f;
        bool made = std::fabs(aspect / (16.f / 9.f) - 1.f) < 0.01f;
        for (u32 i = 0; i < s_wideAspectCount; i++) made |= std::fabs(aspect / s_wideAspects[i] - 1.f) < 0.002f;
        if (!made && n == 4) {  // a card in front of the camera that covers the 4:3 view (fades, films)
            float lo = 1e30f, hi = -1e30f, near = 1e30f, far = -1e30f;
            for (u32 i = 0; i < 4; i++) {
                float e[3];
                eyePosition(p + i * size, vat, e);
                const float x = e[2] < 0.f ? (pr[0] * e[0] + pr[1] * e[2]) / -e[2] : 0.f;
                lo = std::min(lo, x), hi = std::max(hi, x), near = std::min(near, -e[2]), far = std::max(far, -e[2]);
            }
            made = near > 0.f && far - near < 0.01f * far && lo < -0.9f && hi > 0.9f && hi - lo < 2.7f;
        }
        w.x = made ? 1.f : kIn;
        w.offset = made ? kIn : 1.f;
        if (s_hudSides) w.add = -pr[1] > 0.45f ? 1.f - kIn : -pr[1] < -0.45f ? kIn - 1.f : 0.f;
    } else {
        float lo = 1e30f, hi = -1e30f;
        for (u32 i = 0; i < n; i++, p += size) {
            float e[3];
            eyePosition(p, vat, e);
            const float x = pr[0] * e[0] + pr[1];
            lo = std::min(lo, x), hi = std::max(hi, x);
        }
        if (lo > -0.95f || hi < 0.95f) {
            w.x = kIn;
            const float mid = (lo + hi) * 0.5f;
            if (s_hudSides) w.add = lo >= 0.f && mid > 0.45f ? 1.f - kIn : hi <= 0.f && mid < -0.45f ? kIn - 1.f : 0.f;
        }
    }
    if (!(w == s_widening)) s_widening = w, s_dirty |= kDProj;
}

void referencePlane(const u8* p, u32 len, u32 vat, u32 n) {
    if (n < 3) return;
    const u32 size = (len - 3) / n;
    const float *pr = &s_xr[0x20].f, *vp = &s_xr[0x1A].f;
    const bool ortho = s_xr[0x26].u & 1;
    float x[3], y[3], z[3];
    for (u32 v = 0; v < 3; v++) {
        float e[3];
        eyePosition(p + 3 + (n - 3 + v) * size, vat, e);
        const float w = ortho ? 1.f : -e[2], q = ortho ? 1.f : e[2];
        if (w == 0.f) return;
        x[v] = (((pr[0] * e[0] + pr[1] * q * s_widening.offset) / w * s_widening.x + s_widening.add) * vp[0] + vp[3] - s_bias) * s_scaleX;
        y[v] = ((pr[2] * e[1] + pr[3] * q) / w * vp[1] + vp[4] - s_bias + s_shiftY) * s_scaleY;
        z[v] = (pr[4] * e[2] + pr[5]) / w * vp[2] + vp[5];
    }
    const float dx1 = x[1] - x[0], dy1 = y[1] - y[0], dz1 = z[1] - z[0], dx2 = x[2] - x[0], dy2 = y[2] - y[0], dz2 = z[2] - z[0];
    const float det = dx1 * dy2 - dx2 * dy1;
    if (det == 0.f || !std::isfinite(det)) return;
    float a = (dz1 * dy2 - dz2 * dy1) / det, b = (dx1 * dz2 - dx2 * dz1) / det, c = z[0] - a * x[0] - b * y[0];
    if (std::fabs(a) * 640.f + std::fabs(b) * 480.f < 2.f) a = b = 0.f, c = std::min(z[0], 16777214.f);
    if (a == s_plane[0] && b == s_plane[1] && c == s_plane[2]) return;
    s_plane[0] = a, s_plane[1] = b, s_plane[2] = c;
    s_dirty |= kDProj;
}

// --- one frame to the log ------------------------------------------------------------------------
bool s_tracing = false;
void traceDraw(const u8* p, u32 prim, u32 count) {
    // the first vertices on the screen
    static u32 tmp[4 * 32];
    char t[400];
    int len = snprintf(t, sizeof t, "p%u n%u rc%d ge%X z%X bl%X ac%X fog%X vp%.0f,%.0f", prim, count, int(std::find(s_rcs.list, s_rcs.list + s_rcs.count, s_rc) - s_rcs.list), s_bp[0], s_bp[0x40], s_bp[0x41],
                       s_bp[0xF3], bits(s_bp[0xF1], 21, 3), s_xr[0x1D].f, s_xr[0x1E].f);
    const u32 savedNormal = s_lastNormal;
    const float *pr = &s_xr[0x20].f, *vp = &s_xr[0x1A].f;
    const bool ortho = s_xr[0x26].u & 1;
    const u8* s = p + 3;
    for (u32 v = 0; v < std::min(count, 3u); v++) {
        u32* o = tmp;
        s = convert(s, 1, o);
        float in[3];
        u32 pn = s_xr[0x18].u & 63;
        if (s_load->posShort) {
            for (int i = 0; i < 3; i++) in[i] = float(((const s16*)tmp)[i]) * s_load->posScale;
            if (s_load->pn) pn = tmp[1] >> 16;
        } else {
            memcpy(in, tmp, 12);
            if (s_load->pn) pn = tmp[3];
        }
        float e[3];
        for (int r = 0; r < 3; r++) {
            const Word* m = &s_xf[4 * (pn + r)];
            e[r] = m[0].f * in[0] + m[1].f * in[1] + m[2].f * in[2] + m[3].f;
        }
        const float w = ortho ? 1.f : -e[2], cx = pr[0] * e[0] + pr[1] * (ortho ? 1.f : e[2]), cy = pr[2] * e[1] + pr[3] * (ortho ? 1.f : e[2]), cz = pr[4] * e[2] + pr[5];
        len += snprintf(t + len, sizeof t - len, " (%.0f %.0f %.4f w%.1f)", cx / w * vp[0] + vp[3] - s_bias, cy / w * vp[1] + vp[4] - s_bias, (cz / w * vp[2] + vp[5]) / 16777216.f, w);
        for (u32 u = 0; u < s_rc->units && !v; u++)
            if (const u32 z = s_rc->unit[u].shadow; z && z != kFarShadow) {
                const auto row = [&](u32 coord, u32 r) {
                    const Word* m = &s_xf[4 * (matrixRow(coord) + r)];
                    
                    
                    return m[0].f * in[0] + m[1].f * in[1] + m[2].f * in[2] + m[3].f;
                };
                const u32 c = s_rc->unit[u].coord;
                len += snprintf(t + len, sizeof t - len, " [shadow %.3f %.3f %.3f depth %.4f gen %X %X]", row(c, 0), row(c, 1), row(c, 2), row(z - 1, 0), s_xr[0x40 + c].u, s_xr[0x40 + z - 1].u);
            }
    }
    s_lastNormal = savedNormal;
    logf("draw", "%s", t);
}

// --- drawing -----------------------------------------------------------------------------------------
// The vertices' numbers of a draw command, two a dword (the first index of each vertex: all of them are the same)
u32 s_elements[2048];
u32 groundElements(const u8* p, u32 len, u32 n, u32 count) {
    const u32 size = (len - 3) / n;
    const u8* s = p + 3 + s_load->mtxBytes;
    u32* o = s_elements;
    count = std::min(count, 4000u);
    for (u32 i = 0; i + 1 < count; i += 2, s += 2 * size) *o++ = gxBe16(s) | gxBe16(s + size) << 16;
    if (count & 1) *o++ = gxBe16(s);
    return count;
}
u32* putElements(u32* p, u32 nv, u32 count) {
    p = put(p, NV097_SET_BEGIN_END, nv);
    if (count > 1) {
        *p++ = R2_MN(kArrayElement16, count / 2);
        memcpy(p, s_elements, 4 * (count / 2));
        p += count / 2;
    }
    if (count & 1) p = put(p, kArrayElement32, s_elements[count / 2]);
    return put(p, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END);
}

[[gnu::noinline]] void draw(const u8* p, u32 len) {
    const u32 vat = p[0] & 7, prim = (p[0] >> 3) & 7, n = gxBe16(p + 1);
    if (!n || !(s_sizer.vcdLo >> 9 & 3)) return;
    if (bits(s_bp[0], 14, 2) == 3 && prim < 5) {  // everything culled
        if (!(s_bp[0] & 0x80000)) referencePlane(p, len, vat, n), s_lastCulled = true;
        return;
    }
    if (!(s_bp[0] & 0x80000)) {
        s_lastCulled = false;
    } else if (!s_lastCulled) {
        static bool logged = false;
        if (!logged) logged = true, logf("gfx", "zfreeze after a triangle that was drawn: its plane is not taken");
    }
    if (s_passFresh) choosePlace();
    if (vat != s_vatIndex) s_vatIndex = vat, s_dirty |= kDFormat;
    if (s_dirty && s_wide) widen(p + 3, (len - 3) / n, vat, n);
    const bool again = !(s_dirty & ~kRunBits) && s_passes > 1 && !s_tracing;  // like the draw before
    if (s_running && !again) runEnd();
    if (!s_running) {
        toPass(0);
        if (s_dirty) {
            endBatch();
            flushState();
        }
    }
    if (s_clipBottom <= s_clipTop) return;
    s_drawnTop = std::min(s_drawnTop, s_clipTop);
    s_drawnBottom = std::max(s_drawnBottom, s_clipBottom);
    static const u8 kPrim[8] = {8, 8, 5, 6, 7, 2, 4, 1};  // quads, -, triangles, strip, fan, lines, line strip, points
    static const u8 kMin[8] = {4, 4, 3, 3, 3, 2, 2, 1};
    const u32 nv = kPrim[prim];
    u32 count = n;
    if (prim < 2) count &= ~3u;
    else if (prim == 2) count -= count % 3;
    else if (prim == 5) count &= ~1u;
    if (count < kMin[prim]) return;
    if (s_tracing) traceDraw(p, prim, count);
    const bool joins = prim <= 2 || prim == 5 || prim == 7;  // independent primitives: one batch
    if (s_open && (s_open != nv || !joins)) endBatch();
    s_draws++;
    s_verts += count;
    if (s_load->ground) {
        endBatch();
        count = groundElements(p, len, n, count);
        if (s_running && !s_ground.bound) {
            runEnd();
            toPass(0);
            flushState();
        }
        if (!s_running) groundBind();
    }
    if (again && count * (s_load->ground ? 1 : s_load->dwords) < kRunDraw - 8 && (s_running || runStart())) {
        static u32 words[kRunDraw];
        u32* o = words;
        if (s_load->ground) {
            o = putElements(o, nv, count);
        } else {
            o = put(o, NV097_SET_BEGIN_END, nv);
            *o++ = R2_MN(NV097_INLINE_ARRAY, count * s_load->dwords);
            convert(p + 3, count, o);
            o = put(o, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END);
        }
        if (runDraw(words, u32(o - words), count)) {
            s_batches++;
            return;
        }
        toPass(0);
        flushState();
    }
    for (int pass = 0;;) {
        s_vertWork += count * s_vp->length;
        if (s_load->ground) {
            commit(putElements(reserve(count / 2 + 8), nv, count));
            s_batches++;
            if (++pass >= s_passes) break;
            toPass(pass);
            flushState();
            continue;
        }
        const u8* s = p + 3;
        const u32 dw = s_load->dwords;
        if (!s_open) {
            u32* o = reserve(2);
            o = put(o, NV097_SET_BEGIN_END, nv);
            commit(o);
            s_open = nv;
            s_batches++;
        }
        for (u32 left = count; left;) {
            const u32 k = std::min(left, 2040 / dw);
            u32* o = reserve(1 + k * dw);
            *o++ = R2_MN(NV097_INLINE_ARRAY, k * dw);
            s = convert(s, k, o);
            commit(o);
            left -= k;
        }
        if (!joins) endBatch();
        if (++pass >= s_passes) break;
        toPass(pass);
        flushState();
    }
}

// --- display lists ----------------------------------------------------------------------------------
// Nearly all of the game's geometry is in display lists of nothing but draws, the same ones frame
// after frame. Each is converted once into a piece of push buffer, copied into the ring at each use.
// (The GPU could call it like a subroutine, and XEMU's does; a real console's stops for good: the
// second call finds the return address of the first still in use. TimeSplitters-X met the same.) A kept list is good until the game writes to the pages it and its vertex arrays lie
// in (g_memGen: what the data cache wrote back, DMA) and the contents did change; a look at the
// contents now and then catches writes that went around the cache.
struct List {
    u32 addr, size, loader, bases;  // what it is
    u32 at = 0, dwords = 0;         // its vertices in the pool (numbered ones: the others have them in the commands)
    u32* cmd = nullptr;             // the commands, in cached memory: only the processor reads them
    u32 cmdWords = 0;
    u32 gens, sum;
    u32 lastUse, nextLook, looks;   // frames
    u32 draws, verts, normal;       // (normal: s_lastNormal after it)
    s16 next = -1;
    u8 ranges = 0;
    bool numbered = false;          // each vertex is in it once, and the draws have their numbers
    struct {
        u32 at, bytes;              // MEM1 it was made from: itself, then what it uses of the arrays
    } range[7];
};
constexpr int kLists = 2048, kListBuckets = 1024;
constexpr u32 kListWords = 200000;   // the largest kept, dwords (the Death Star's surface is 27000, one of Tatooine's 41600)
List* s_lists = nullptr;
s16 s_listBuckets[kListBuckets];
int s_listHead = 0, s_listTail = 0;  // a ring of entries over a ring of memory: the oldest go first
u32* s_listPool = nullptr;
u32 s_listPoolWords = 0, s_listPoolPhys = 0, s_listNext = 0;
bool s_listShort = false;  // the second part would have been needed
// Its second part, from here on: no list lies in both
u32* s_listPool2 = nullptr;
u32 s_listCut = 0, s_listPool2Phys = 0;
constexpr u32 kListCmdMost = 160 * 1024;  // of the commands of all lists together, dwords
u32 s_listCmdWords = 0;
struct {
    u32 calls, made, changed, dropped, loose;
} s_listStats;
void freeCommands(List& e) {
    s_listCmdWords -= e.cmdWords;
    free(e.cmd);
    e.cmd = nullptr, e.cmdWords = 0;
}
struct Restless {
    u32 addr = 0, until = 0;  // lists whose contents keep changing are not worth keeping
} s_restless[256];

u32 rangeGens(const List& e) {
    u32 g = 0;
    for (int i = 0; i < e.ranges; i++)
        for (u32 p = e.range[i].at >> 12; p <= (e.range[i].at + e.range[i].bytes - 1) >> 12; p++) g += g_memGen[p];
    return g;
}
u32 rangeSum(const List& e) {
    u32 a = 0, b = 0;
    for (int i = 0; i < e.ranges; i++) {
        const u32* w = reinterpret_cast<const u32*>(physPtr(e.range[i].at & ~3u, e.range[i].bytes));
        if (!w) continue;
        u32 n = (e.range[i].bytes + (e.range[i].at & 3) + 3) / 4;
        for (; n >= 8; n -= 8) {
            simd::near(w + 32);
            for (int k = 0; k < 8; k++) a += *w++, b += a;
        }
        for (; n; n--) a += *w++, b += a;
    }
    return a ^ (b << 7 | b >> 25);
}
void dropOldestList() {
    List& e = s_lists[s_listTail];
    if (e.addr) {
        s16* b = &s_listBuckets[(e.addr >> 5 ^ e.addr >> 15) & (kListBuckets - 1)];
        while (*b >= 0 && *b != s_listTail) b = &s_lists[*b].next;
        if (*b >= 0) *b = e.next;
        s_listStats.dropped++;
    }
    freeCommands(e);
    s_listTail = (s_listTail + 1) % kLists;
}
// The oldest is still drawn: its place in memory stays its own, and it is the newest from here on
void keepOldestList() {
    List& e = s_lists[s_listTail];
    s16* b = &s_listBuckets[(e.addr >> 5 ^ e.addr >> 15) & (kListBuckets - 1)];
    while (*b >= 0 && *b != s_listTail) b = &s_lists[*b].next;
    s_lists[s_listHead] = e;
    if (*b >= 0) *b = s16(s_listHead);
    if (e.dwords) s_listNext = e.at + e.dwords;
    e.addr = 0;
    e.cmd = nullptr, e.cmdWords = 0;  // (the new entry's)
    s_listHead = (s_listHead + 1) % kLists, s_listTail = (s_listTail + 1) % kLists;
}
// Room for n dwords at the ring's head; false: what is drawn these frames leaves none
bool listRoom(u32 n) {
    if (n > std::max(s_listCut, s_listPoolWords - s_listCut)) return false;
    for (u32 kept = 0, turns = 0; kept <= s_listPoolWords && turns < 2 * kLists; turns++) {
        const List& e = s_lists[s_listTail];
        // the oldest that has something in the pool is the one in the way (small lists have nothing there)
        u32 way = s_listTail;
        while (way != s_listHead && !s_lists[way].dwords) way = (way + 1) % kLists;
        const u32 at = s_lists[way].at;
        const u32 age = u32(s_frames) - e.lastUse;
        const bool old = e.addr ? age >= 16 : age >= 4;
        if ((s_listHead + 1) % kLists == s_listTail) {  // (no entry left)
            if (!old) return false;
            dropOldestList();
            continue;
        }
        const bool first = s_listNext < s_listCut;
        const u32 end = first ? s_listCut : s_listPoolWords;
        const bool wraps = s_listNext + n > end;
        if (!n || way == s_listHead || (wraps ? at < s_listNext || at >= end : at >= s_listNext + n || at < s_listNext)) {
            if (!n || !wraps) return true;
            s_listShort = true;
            s_listNext = first && end < s_listPoolWords ? end : 0;  // the rest of this part goes, then on in the other
            kept++;
            continue;
        }
        if (old) dropOldestList();
        else if (e.addr) kept += e.dwords, keepOldestList();
        else return false;  // (given up a moment ago: the GPU may still read it)
    }
    return false;
}

bool commandRoom(u32 n) {
    if (n > kListCmdMost) return false;
    for (u32 turns = 0; s_listCmdWords + n > kListCmdMost; turns++) {
        const List& e = s_lists[s_listTail];
        if (s_listTail == s_listHead || turns == kLists) return false;
        if (u32(s_frames) - e.lastUse >= (e.addr ? 16u : 4u)) dropOldestList();
        else if (e.addr && (s_listHead + 1) % kLists != s_listTail) keepOldestList();
        else return false;
    }
    return true;
}

// The bytes of the arrays the list's vertices use, and that it is only draws of one format
bool listRanges(List& e, const u8* p, u32 vat) {
    const Loader& L = *s_load;
    u32 lo[12], hi[12];
    for (int i = 0; i < 12; i++) lo[i] = ~0u, hi[i] = 0;
    const u8 *s = p, *const end = p + e.size;
    while (s < end) {
        if (!*s) {
            s++;
            continue;
        }
        if (*s < 0x80 || *s >= 0xC0 || (*s & 7) != vat || s + 3 > end) return false;
        u32 n = gxBe16(s + 1);
        e.draws++, e.verts += n;
        s += 3;
        for (; n; n--) {
            s += L.mtxBytes;
            for (int i = 0; i < L.count; i++) {
                const Op& o = L.ops[i];
                if (!o.index) {
                    s += o.bytes;
                    continue;
                }
                u32 x;
                if (o.index == 1) x = *s++;
                else x = (s[0] << 8) | s[1], s += 2;
                lo[o.array] = std::min(lo[o.array], x);
                hi[o.array] = std::max(hi[o.array], x);
            }
        }
        if (s > end) return false;
    }
    e.range[0] = {e.addr & 0x01FFFFFF, e.size};
    e.ranges = 1;
    for (int i = 0; i < L.count; i++) {
        const Op& o = L.ops[i];
        if (!o.index || lo[o.array] == ~0u) continue;
        if (e.ranges == 7) return false;
        const u32 base = s_cp[0xA0 + o.array] & 0x03FFFFFF;
        e.range[e.ranges++] = {base + lo[o.array] * s_arrayStride[o.array], (hi[o.array] - lo[o.array]) * s_arrayStride[o.array] + o.bytes};
        lo[o.array] = ~0u;
        if (e.range[e.ranges - 1].at + e.range[e.ranges - 1].bytes > kMem1Mapped) return false;
    }
    return true;
}

// What listConvert needs at most
u32 listWords(const List& e) {
    const u32 vertices = e.verts * s_load->dwords;
    return vertices + vertices / 1024 + 8 * e.draws + 16;
}
// The list as push buffer
u32 listConvert(const u8* p, u32 size, u32* const to) {
    static const u8 kPrim[8] = {8, 8, 5, 6, 7, 2, 4, 1}, kMin[8] = {4, 4, 3, 3, 3, 2, 2, 1};
    const u32 dw = s_load->dwords, stride = [&] {  // bytes a vertex in the list
        u32 b = s_load->mtxBytes;
        for (int i = 0; i < s_load->count; i++) b += s_load->ops[i].index ? s_load->ops[i].index : s_load->ops[i].bytes;
        return b;
    }();
    u32* o = to;
    const u8 *s = p, *const end = p + size;
    u32 open = 0;
    while (s < end) {
        if (!*s) {
            s++;
            continue;
        }
        const u32 prim = (*s >> 3) & 7, n = gxBe16(s + 1), nv = kPrim[prim];
        const u8 *v = s + 3, *const next = v + n * stride;
        s = next;
        u32 count = n;
        if (prim < 2) count &= ~3u;
        else if (prim == 2) count -= count % 3;
        else if (prim == 5) count &= ~1u;
        if (count < kMin[prim]) continue;
        const bool joins = prim <= 2 || prim == 5 || prim == 7;
        if (open && (open != nv || !joins)) o = put(o, NV097_SET_BEGIN_END, 0), open = 0;
        if (!open) o = put(o, NV097_SET_BEGIN_END, nv), open = nv;
        while (count) {
            const u32 k = std::min(count, 2040 / dw);
            *o++ = R2_MN(NV097_INLINE_ARRAY, k * dw);
            v = convert(v, k, o);
            count -= k;
        }
        if (!joins) o = put(o, NV097_SET_BEGIN_END, 0), open = 0;
    }
    if (open) o = put(o, NV097_SET_BEGIN_END, 0);
    return u32(o - to);
}

// The same with each vertex in the pool once and the draws as numbers of them: strips share many, so it is shorter, and
// the chip takes a vertex it has just worked out from its cache. First which vertices are the same: those with the
// same numbers and bytes in the list.
struct Numbers {
    u32* first = nullptr;   // where in the list each comes for the first time
    u16* number = nullptr;  // of each vertex drawn
    u32 count = 0, words = 0;
    ~Numbers() { free(first); }
    bool find(const List& t, const u8* p, u32 stride) {
        const u32 most = std::min(t.verts, 0xFFFFu);
        u32 slots = 64;
        while (slots < 2 * most) slots *= 2;
        first = static_cast<u32*>(malloc(4 * most + 2 * t.verts + 2 * slots));
        if (!first) return false;
        number = reinterpret_cast<u16*>(first + most);
        u16* const table = number + t.verts;
        memset(table, 0xFF, 2 * slots);
        u32 v = 0;
        for (const u8 *s = p, *const end = p + t.size; s < end;) {
            if (!*s) {
                s++;
                continue;
            }
            u32 n = gxBe16(s + 1);
            words += n / 2 + n % 2 * 2 + 5 + n / 2000;
            for (s += 3; n; n--, s += stride) {
                u32 h = 0;
                for (u32 i = 0; i < stride; i++) h = (h ^ s[i]) * 0x01000193u;
                for (h ^= h >> 15;; h++) {
                    u16& e = table[h & (slots - 1)];
                    if (e == 0xFFFF) {
                        if (count >= most) return false;
                        first[count] = u32(s - p);
                        e = u16(count++);
                    } else if (memcmp(p + first[e], s, stride)) {
                        continue;
                    }
                    number[v++] = e;
                    break;
                }
            }
        }
        return true;
    }
};
u32 listStride() {  // bytes a vertex in the list
    u32 b = s_load->mtxBytes;
    for (int i = 0; i < s_load->count; i++) b += s_load->ops[i].index ? s_load->ops[i].index : s_load->ops[i].bytes;
    return b;
}
constexpr u32 kNumberedExtra = 16 * 4 + 8;
u32 listConvertNumbered(const u8* p, u32 size, const Numbers& all, u32 pool, u32* const to) {
    static const u8 kPrim[8] = {8, 8, 5, 6, 7, 2, 4, 1}, kMin[8] = {4, 4, 3, 3, 3, 2, 2, 1};
    const u32 dw = s_load->dwords, stride = listStride();
    const bool second = pool >= s_listCut;
    u32* o = second ? s_listPool2 + (pool - s_listCut) : s_listPool + pool;
    const u32 at = second ? s_listPool2Phys + 4 * (pool - s_listCut) : s_listPoolPhys + 4 * pool;
    for (u32 i = 0; i < all.count; i++) convert(p + all.first[i], 1, o);
    o = to;
    for (u32 i = 0; i < 16; i++)
        if (s_load->slotAt[i] != 0xFF) {
            o = put(o, NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * i, s_load->fmt[i] | dw * 4 << 8);
            o = put(o, NV097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * i, at + 4 * s_load->slotAt[i]);
        }
    const u16* v = all.number;
    const u8* last = nullptr;
    for (const u8 *s = p, *const end = p + size; s < end;) {
        if (!*s) {
            s++;
            continue;
        }
        const u32 prim = (*s >> 3) & 7, n = gxBe16(s + 1);
        const u16* x = v;
        v += n;
        s += 3 + n * stride;
        if (n) last = s - stride;
        u32 count = n;
        if (prim < 2) count &= ~3u;
        else if (prim == 2) count -= count % 3;
        else if (prim == 5) count &= ~1u;
        if (count < kMin[prim]) continue;
        o = put(o, NV097_SET_BEGIN_END, kPrim[prim]);
        for (u32 left = count / 2; left;) {
            const u32 k = std::min(left, 2000u);
            *o++ = R2_MN(kArrayElement16, k);
            for (u32 i = 0; i < k; i++, x += 2) *o++ = x[0] | u32(x[1]) << 16;
            left -= k;
        }
        if (count & 1) o = put(o, kArrayElement32, *x);
        o = put(o, NV097_SET_BEGIN_END, 0);
    }
    for (u32 i = 0; i < 16; i++)  // (vertices in the stream follow each other as they are)
        if (s_load->slotAt[i] != 0xFF) o = put(o, NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * i, s_load->fmt[i]);
    if (s_load->normal && last) {  // (s_lastNormal is that of the last one)
        u32 none[64], *n = none;
        convert(last, 1, n);
    }
    return u32(o - to);
}
// The pool's second part is the game's own two frame buffers (it puts them there before anything
// else, for good): what would be copied into them goes straight to the screen here. The front end
// has few lists and more textures than fit: there, and in missions whose lists fit without it, the textures have it.
enum { kListsHaveIt, kTexturesHaveIt, kNoneYet } s_secondPart = kNoneYet;
u32 s_secondBytes = 0;
void sharePools() {  // between two frames
    constexpr u32 kFirst = 0x25CAE0, kSecond = 0x2F8EE0, kFrom = (kFirst + 0xFFF) & ~0xFFFu, kTo = (2 * kSecond - kFirst) & ~0xFFFu;
    static bool done = false;
    static u32 checkedAt = 0, evictions = 0, asked = 0;
    if (!s_listPool || s_frames < 60) return;
    if (!done) {
        done = true;
        if (viKnows(kFirst) && viKnows(kSecond) && (s_listPool2 = xboxWriteCombined(kFrom, kTo - kFrom, s_listPool))) s_listPool2Phys = g_mem1Phys + kFrom;
        else if ((s_listPool2 = static_cast<u32*>(MmAllocateContiguousMemoryEx(kTo - kFrom, 0, 0x03FFFFFF, 0x1000, PAGE_READWRITE | PAGE_WRITECOMBINE))))
            s_listPool2Phys = MmGetPhysicalAddress(s_listPool2);
        if (!s_listPool2) return;
        s_secondBytes = kTo - kFrom;
        texLend(s_listPool2, s_listPool2Phys, s_secondBytes);
        s_secondPart = kTexturesHaveIt;
        logf("gfx", "%u KiB more for textures or display lists, at %08X", s_secondBytes >> 10, s_listPool2Phys);
    }
    if (s_secondPart == kNoneYet || (!s_listShort && u32(s_frames) - checkedAt < 60)) return;
    checkedAt = s_frames;
    u32 live = 0;
    for (int i = s_listTail; i != s_listHead; i = (i + 1) % kLists)
        if (s_lists[i].addr && u32(s_frames) - s_lists[i].lastUse < 60) live += s_lists[i].dwords;
    const u32 gone = texStats().evictions - evictions;
    evictions += gone;
    if (s_secondPart == kTexturesHaveIt) {
        const bool needed = s_listShort && live > s_listCut / 3;
        s_listShort = false;
        if (!needed) return;
        r2gpu_wait(r2gpu_fence());
        if (!texGiveBack(asked++ > 60)) return;
        s_listPoolWords = s_listCut + s_secondBytes / 4;
        s_secondPart = kListsHaveIt;
        for (Restless& w : s_restless) w = {};  // (those there was no room for are asked about again)
    } else {
        s_listShort = false;
        if (live > s_listCut / 4 || gone < 100) return;
        r2gpu_wait(r2gpu_fence());
        while (s_listTail != s_listHead) dropOldestList();
        s_listNext = 0, s_listPoolWords = s_listCut;
        texLend(s_listPool2, s_listPool2Phys, s_secondBytes);
        s_secondPart = kTexturesHaveIt;
    }
    asked = 0;
    static u32 logs = 0;
    if (logs++ < 40) logf("gfx", "frame %u: the %s have the second part (%u KiB of lists in use, %u textures evicted)", u32(s_frames), s_secondPart == kListsHaveIt ? "lists" : "textures", live / 256, gone);
}

bool s_listFresh = false;  // the chip may still hold vertices that lay where new ones do

bool drawList(u32 addr, const u8* p, u32 size) {
    if (s_skipDraws || s_tracing || !s_listPool) return false;
    const u8* s = p;
    while (s < p + size && !*s) s++;
    if (s == p + size) return true;
    if (*s < 0x80 || *s >= 0xC0 || !(s_sizer.vcdLo >> 9 & 3)) return false;
    if (bits(s_bp[0], 14, 2) == 3) return false;  // (everything culled: draw() looks at some)
    if (s_bp[0] & 0x80000) {
        if (!s_lastCulled) return false;
    } else {
        s_lastCulled = false;
    }
    Restless& w = s_restless[(addr >> 5 ^ addr >> 13) & 255];
    const u32 frame = u32(s_frames);
    if (w.addr == addr && s32(w.until - frame) > 0) {
        s_listStats.loose++;
        return false;
    }
    const u32 vat = *s & 7;
    if (s_passFresh) choosePlace();
    if (vat != s_vatIndex) s_vatIndex = vat, s_dirty |= kDFormat;
    if (s_dirty && s_wide) {  // (by the list's first draw)
        const u32 n = gxBe16(s + 1);
        const size_t len = n ? s_sizer.length(s, size_t(p + size - s)) : 0;
        if (len > 3) widen(s + 3, u32(len - 3) / n, vat, n);
    }
    const bool again = !(s_dirty & ~kRunBits) && s_passes > 1;  // like the draw before
    if (s_running && !again) runEnd();
    if (!s_running) {
        endBatch();
        toPass(0);
        if (s_dirty) flushState();
    }
    if (s_clipBottom <= s_clipTop) return true;
    u32 bases = 0;
    for (u32 m = s_load->arrays; m; m &= m - 1) {
        const u32 a = u32(__builtin_ctz(m));
        bases = (bases << 5 | bases >> 27) + (s_cp[0xA0 + a] & 0x03FFFFFF) + (s_arrayStride[a] << 26);
    }
    s16& bucket = s_listBuckets[(addr >> 5 ^ addr >> 15) & (kListBuckets - 1)];
    int found = bucket;
    while (found >= 0) {
        const List& e = s_lists[found];
        if (e.addr == addr && e.size == size && e.loader == s_load->id && e.bases == bases) break;
        found = e.next;
    }
    if (found >= 0) {
        List& e = s_lists[found];
        if (e.lastUse != frame) {
            const u32 g = rangeGens(e);
            if (g != e.gens || s32(frame - e.nextLook) >= 0) {
                e.gens = g;
                e.nextLook = frame + (e.looks < 5 ? 1u << e.looks++ : 32);
                if (rangeSum(e) != e.sum) {
                    // (its place in the ring stays taken until its turn comes)
                    s16* b = &bucket;
                    while (*b != found) b = &s_lists[*b].next;
                    *b = e.next;
                    if (e.looks < 5) w = {addr, frame + 120};  // changed soon after it was made
                    e.addr = 0;
                    freeCommands(e);
                    found = -1;
                    s_listStats.changed++;
                }
            }
        }
    }
    if (found < 0) {
        List t{};
        t.addr = addr, t.size = size, t.loader = s_load->id, t.bases = bases;
        if (!listRanges(t, p, vat)) return false;
        Numbers numbers;
        const u32 plain = listWords(t);
        u32 most = plain, vertices = 0;  // (dwords of commands, of vertices in the pool)
        if (t.verts >= 32 && s_load->dwords <= 32 && numbers.find(t, p, listStride())) {
            const u32 v = numbers.count * s_load->dwords, n = numbers.words + kNumberedExtra;
            if (n < plain - plain / 4) most = n, vertices = v, t.numbered = true;  // (what is left to copy at each use counts)
        }
        if (most + vertices <= kListWords && commandRoom(most) && listRoom(vertices)) t.cmd = static_cast<u32*>(malloc(4 * most));
        if (!t.cmd) {
            s_listStats.loose++;
            w = {addr, frame + 120};
            static u32 said = 0;
            if (most + vertices > kListWords && said++ < 10) logf("gfx", "a list at %08X with %u vertices of %u dwords is too long to keep", addr, t.verts, s_load->dwords);
            return false;
        }
        t.at = s_listNext;
        t.dwords = vertices;
        if (t.numbered) {
            t.cmdWords = listConvertNumbered(p, size, numbers, s_listNext, t.cmd);
            s_listFresh = true;
        } else {
            t.cmdWords = listConvert(p, size, t.cmd);
        }
        s_listCmdWords += t.cmdWords;
        t.normal = s_lastNormal;
        t.gens = rangeGens(t);
        t.sum = rangeSum(t);
        t.nextLook = frame + 1;
        s_listNext += t.dwords;
        found = s_listHead;
        t.next = bucket;
        bucket = s16(found);
        s_lists[found] = t;
        s_listHead = (s_listHead + 1) % kLists;
        s_listStats.made++;
    }
    List& e = s_lists[found];
    e.lastUse = frame;
    if (s_load->normal) s_lastNormal = e.normal;
    s_drawnTop = std::min(s_drawnTop, s_clipTop);
    s_drawnBottom = std::max(s_drawnBottom, s_clipBottom);
    s_draws += e.draws, s_verts += e.verts;
    s_listStats.calls++;
    if (e.numbered) s_ground.bound = 0;  // (it says itself where its vertices are)
    if (s_listFresh) {
        s_listFresh = false;
        if (s_running) {
            runEnd();
            toPass(0);
            flushState();
        }
        commit(put(reserve(2), kBreakVertexCache, 0));
    }
    if (again && (s_running || runStart())) {
        const Commands c{e.cmd, e.cmdWords};
        if (runDraw(nullptr, 0, e.verts, &c)) {
            s_batches++;
            for (int i = 0; i < s_runPasses; i++) s_listWork += e.verts * s_run[i].vp->length;
            return true;
        }
        toPass(0);
        flushState();
    }
    for (int pass = 0;;) {
        s_vertWork += e.verts * s_vp->length, s_listWork += e.verts * s_vp->length;
        s_batches++;
        sendList(e.cmd, e.cmdWords);
        if (++pass >= s_passes) break;
        toPass(pass);
        flushState();
        if (s_load->id != e.loader) {
            static bool logged = false;
            if (!logged) logged = true, logf("gfx", "a later pass has other vertices");
            break;
        }
    }
    return true;
}

bool listInit(u32 bytes) {
    s_listPool = static_cast<u32*>(MmAllocateContiguousMemoryEx(bytes, 0, 0x03FFFFFF, 0x1000, PAGE_READWRITE | PAGE_WRITECOMBINE));
    s_lists = static_cast<List*>(calloc(kLists, sizeof(List)));
    if (!s_listPool || !s_lists) return s_listPool = nullptr, false;
    s_listPoolPhys = MmGetPhysicalAddress(s_listPool);
    s_listPoolWords = s_listCut = bytes / 4;
    memset(s_listBuckets, 0xFF, sizeof s_listBuckets);
    return true;
}

// --- frames and copies ----------------------------------------------------------------------------
void setTarget() {
    u32* p = reserve(16);
    *p++ = R2_M(NV097_SET_SURFACE_CLIP_HORIZONTAL, 6);
    *p++ = u32(s_width) << 16;
    *p++ = u32(s_height) << 16;
    *p++ = (NV097_SET_SURFACE_FORMAT_TYPE_PITCH << 8) | (NV097_SET_SURFACE_FORMAT_ZETA_Z24S8 << 4) |
           (r2gpu_cfg.bytesPerPixel == 4 ? NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8 : NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5);
    *p++ = r2gpu_colorPitch | (r2gpu_zetaPitch << 16);
    *p++ = r2gpu_backBuffer();
    *p++ = r2gpu_zetaBuffer();
    commit(p);
}

// back buffer pixels [x0, x1) x [y0, y1)
void clearRect(int x0, int y0, int x1, int y1, u32 what, u32 argb, u32 z) {
    x0 = std::max(x0, 0), y0 = std::max(y0, 0), x1 = std::min(x1, s_width), y1 = std::min(y1, s_height);
    if (x1 <= x0 || y1 <= y0 || !what) return;
    endBatch();
    u32* p = reserve(10);
    *p++ = R2_M(NV097_SET_CLEAR_RECT_HORIZONTAL, 2);
    *p++ = (u32(x1 - 1) << 16) | x0;
    *p++ = (u32(y1 - 1) << 16) | y0;
    *p++ = R2_M(NV097_SET_ZSTENCIL_CLEAR_VALUE, 3);
    *p++ = z << 8;
    *p++ = r2gpu_cfg.bytesPerPixel == 4 ? argb : ((argb >> 8) & 0xF800) | ((argb >> 5) & 0x7E0) | ((argb >> 3) & 31);
    *p++ = what;
    commit(p);
}
u32 clearColor() { return (bits(s_bp[0x4F], 8, 8) << 24) | ((s_bp[0x4F] & 255) << 16) | (bits(s_bp[0x50], 8, 8) << 8) | (s_bp[0x50] & 255); }
constexpr u32 kClearColor = 0xF0, kClearDepth = 0x03;
// what a copy's clear clears: what the pixel engine may write
u32 clearMask() { return (s_bp[0x41] & 8 ? 0x70 : 0) | (s_bp[0x41] & 0x10 ? 0x80 : 0) | (s_bp[0x40] & 0x10 ? kClearDepth : 0); }

// The game draws a letterboxed scene at the top of the EFB and copies it to the middle of its
// frame buffer. Here it is drawn where it will be seen, going by where the last frame's copies went.
int s_nextShiftY = 0;
int s_shownTop = 0, s_shownBottom = 480;  // screen rows the frame's copies show

// Where the frames' time goes: the CPU's work, its waits for the GPU, and nothing to do (the game
// waits for a retrace)
struct {
    u64 last = 0, idle = 0;
    u32 work = 0, wait = 0, rest = 0, worst = 0, frames = 0, gpu = 0, gpuWorst = 0;  // us, since the last report
    u32 length[7] = {};  // frames by how many retraces long they were
} s_time;
// How far the finer models of the ground reach, as a part of what the game asks for: a little less than all of it while
// frames take longer than 1/30 of a second, and all of it again once they do not
float s_detail = 1.f;
void chooseDetail(u32 work) {
    constexpr float kLeast = .7f;
#ifdef R2_DETAIL
    s_detail = R2_DETAIL;
    return;
#endif
    static float s_mean = 0.f;  // of the last frames, ms
    s_mean += (std::min(float(work) * .001f, 60.f) - s_mean) * .1f;
    if (s_mean > 32.f) s_detail = std::max(kLeast, s_detail - .01f);
    else if (s_mean < 29.f) s_detail = std::min(1.f, s_detail + .004f);
}

void timeFrame() {
    const u64 now = tbNow();
    const u32 all = u32((now - s_time.last) * 10 / 405), rest = u32((g_idleTb - s_time.idle) * 10 / 405), wait = u32(r2gpu_waitTsc * 3 / 2200);
    s_time.last = now, s_time.idle = g_idleTb;
    r2gpu_waitTsc = 0;
    const u32 work = all > rest + wait ? all - rest - wait : 0;
    s_time.work += work, s_time.wait += wait, s_time.rest += rest;
    s_time.worst = std::max(s_time.worst, work);
    const u32 gpu = r2gpu_drawTsc / 733;
    s_time.gpu += gpu, s_time.gpuWorst = std::max(s_time.gpuWorst, gpu);
    s_time.length[std::min(6u, (all + 8000) / 16683)]++;
    s_time.frames++;
    chooseDetail(work);
}

void endFrame() {
    timeFrame();
    if (s_wide) setGameAspect(16.0 / 9.0);
    s_passFresh = true;
    endBatch();
    // what the game drew outside the picture it copies is not seen
    clearRect(0, 0, s_width, s_shownTop, 0x70, 0, 0);
    clearRect(0, s_shownBottom, s_width, s_height, 0x70, 0, 0);
    runEnd();
    const u32 fence = r2gpu_fence();
    r2gpu_flip();
    texFrameEnd(fence);
    xbox::at("waiting for the GPU, frame", u32(s_frames));
    xbox::perfIdle(false);
    r2gpu_wait(s_frameFence);  // the CPU works at most a frame ahead
    xbox::perfIdle(true);
    s_frameFence = fence;
    setTarget();
    clearRect(0, 0, s_width, s_height, kClearColor | kClearDepth, clearColor(), s_bp[0x51] & 0xFFFFFF);
    s_drawnTop = 0x7FFF, s_drawnBottom = -1;
    s_doneTop = s_doneBottom = 0;
    s_topCopied = false;
    s_shownTop = s_height, s_shownBottom = 0;
    sharePools();
    unbind();
    s_dirty |= kDTex | kDScissor;
    s_wantShiftY = s_nextShiftY;
    s_frames++;
    if (s_tracing = xbox::g_traceFrame) xbox::g_traceFrame = false, logf("draw", "frame");
    if (s_frames == 1) xbox::screenLog(false);
    if (s_frames == 120) xbox::logAtOnce(false);  // (it got going)
    xbox::at("drawing frame", u32(s_frames));
}

// A rectangle of the back buffer into a texture, as the EFB copy hardware converts it
void copyToTexture(u32 v, int x0, int y0, u32 w, u32 h) {
    const bool half = v & 0x200;
    const u32 dw = half ? (w + 1) / 2 : w, dh = half ? (h + 1) / 2 : h;
    const u32 f = bits(v, 4, 3) | (bits(v, 3, 1) << 3);
    const bool intensity = bits(v, 15, 2) == 3, depth = (s_bp[0x43] & 7) == 3;
    static u32 logs = 0;
    if ((logs < 8 || w > 200) && ++logs < 60)
        logf("gfx", "EFB copy %d,%d %ux%u%s format %u%s%s -> %08X", x0, y0, w, h, half ? " halved" : "", f, intensity ? " intensity" : "",
             depth ? " depth" : "", s_bp[0x4B] << 5);
    if (depth && f != 1) return;  // (only 8-bit ones are used)
    // which GX texture format the game will read it as (for its size in memory)
    static const u8 kFormat[16] = {0, 1, 2, 3, 4, 5, 6, 1, 1, 1, 1, 3, 3, 0, 0, 0};
    u32 row = 0;
    // (one component alone: a byte a pixel)
    const bool one = !depth && (intensity ? f < 2 : f < 2 || (f >= 7 && f <= 10));
    const Tex* t = texCopyTarget((s_bp[0x4B] & 0xFFFFFF) << 5, dw, dh, f == 4 || depth ? 16 : one ? 8 : 32, depth, kFormat[f], dw, dh, row);
    if (!t) return;
    noteCopy((s_bp[0x4B] & 0xFFFFFF) << 5, depth);
    const u32 th = t->rect & 0xFFFF;  // (the target's height)
    if (row >= th) return;
    endBatch();
    const bool hasAlpha = (s_bp[0x43] & 7) == 1;
    // red, green, blue weights when one component goes everywhere
    u32 weights = 0;
    bool alphaAll = false, keepAlpha = false;
    if (intensity) weights = 0x428119, keepAlpha = f == 2 || f == 3;
    else if (f == 0 || f == 1 || f == 8) weights = 0xFF0000;
    else if (f == 2 || f == 3) weights = 0xFF0000, keepAlpha = true;
    else if (f == 7) alphaAll = true;
    else if (f == 9) weights = 0x00FF00;
    else if (f == 10) weights = 0x0000FF;
    static u32 code[4 * 8];
    static int codeLength = 0;
    if (!codeLength) codeLength = vpCopyProgram(code);

    u32* p = reserve(200);
    p = put(p, NV097_WAIT_FOR_IDLE, 0);
    *p++ = R2_M(NV097_SET_SURFACE_CLIP_HORIZONTAL, 6);
    *p++ = dw << 16;
    *p++ = th << 16;
    *p++ = (NV097_SET_SURFACE_FORMAT_TYPE_PITCH << 8) |
           (t->bytesPerPixel == 1 ? (NV097_SET_SURFACE_FORMAT_ZETA_Z16 << 4) | NV097_SET_SURFACE_FORMAT_COLOR_LE_B8 :
            t->bytesPerPixel == 2 ? (NV097_SET_SURFACE_FORMAT_ZETA_Z16 << 4) | (depth ? NV097_SET_SURFACE_FORMAT_COLOR_LE_G8B8 : NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5)
                                  : (NV097_SET_SURFACE_FORMAT_ZETA_Z24S8 << 4) | NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8);
    *p++ = (t->pitchReg >> 16) | (r2gpu_zetaPitch << 16);
    *p++ = t->offset;
    *p++ = r2gpu_zetaBuffer();
    p = put(p, NV097_SET_DEPTH_TEST_ENABLE, 0);
    p = put(p, NV097_SET_DEPTH_MASK, 0);
    p = put(p, NV097_SET_BLEND_ENABLE, 0);
    p = put(p, NV097_SET_LOGIC_OP_ENABLE, 0);
    p = put(p, NV097_SET_ALPHA_TEST_ENABLE, 0);
    p = put(p, NV097_SET_CULL_FACE_ENABLE, 0);
    p = put(p, NV097_SET_FOG_ENABLE, 0);
    p = put(p, NV097_SET_COLOR_MASK, 0x01010101);
    *p++ = R2_M(NV097_SET_WINDOW_CLIP_HORIZONTAL, 8);
    for (int i = 0; i < 8; i++) *p++ = (dw - 1) << 16;
    *p++ = R2_M(NV097_SET_WINDOW_CLIP_VERTICAL, 8);
    for (int i = 0; i < 8; i++) *p++ = (th - 1) << 16;
    // the back buffer as texture 0, or the depth buffer: its Z24 S8 read as A8 R8 G8 B8
    *p++ = R2_M(NV097_SET_TEXTURE_OFFSET, 2);
    *p++ = depth ? r2gpu_zetaBuffer() : r2gpu_backBuffer();
    *p++ = 1u | (1u << 3) | (2u << 4) | ((r2gpu_cfg.bytesPerPixel == 4 || depth ? 0x12u : 0x11u) << 8) | (1u << 16);
    *p++ = R2_M(NV097_SET_TEXTURE_ADDRESS, 4);
    *p++ = 0x00030303;
    *p++ = NV097_SET_TEXTURE_CONTROL0_ENABLE;
    *p++ = (depth ? r2gpu_zetaPitch : r2gpu_colorPitch) << 16;
    *p++ = 0x2000 | (depth ? (1u << 16) | (1u << 24) : (2u << 16) | (2u << 24));
    *p++ = R2_M(NV097_SET_TEXTURE_IMAGE_RECT, 2);
    *p++ = (u32(s_width) << 16) | s_height;
    *p++ = 0;
    // combiners
    p = put(p, NV097_SET_SHADER_STAGE_PROGRAM, 1);
    if (depth) {
        // green: the high 8 bits (alpha), blue: the next (red), as a 16-bit depth texture has them
        // (red too: XEMU keeps this surface's low byte from there)
        *p++ = R2_M(NV097_SET_COMBINER_ALPHA_ICW, 1);
        *p++ = 0x10101010;
        p = put(p, NV097_SET_COMBINER_ALPHA_OCW, 0);
        *p++ = R2_M(NV097_SET_COMBINER_COLOR_ICW, 2);
        *p++ = 0x08010000;  // red everywhere
        *p++ = 0x18020C01;
        *p++ = R2_M(NV097_SET_COMBINER_COLOR_OCW, 2);
        *p++ = (1u << 13) | (0xCu << 4);  // A . B to R0
        *p++ = 0xC00;
        *p++ = R2_M(NV097_SET_COMBINER_FACTOR0, 2);
        *p++ = 0xFF0000;
        *p++ = 0xFF00FF;
        *p++ = R2_M(NV097_SET_COMBINER_FACTOR1, 2);
        *p++ = 0;
        *p++ = 0x00FF00;
        p = put(p, NV097_SET_COMBINER_CONTROL, 2 | (1u << 12) | (1u << 16));
    } else if (weights) {
        // dot product with the weights, then to all of it (alpha from its blue)
        *p++ = R2_M(NV097_SET_COMBINER_ALPHA_ICW, 2);
        *p++ = 0x10101010;
        *p++ = keepAlpha && hasAlpha ? 0x18301010 : keepAlpha ? 0x30301010 : 0x0C301010;
        *p++ = R2_M(NV097_SET_COMBINER_ALPHA_OCW, 2);
        *p++ = 0;
        *p++ = 0xC00;
        *p++ = R2_M(NV097_SET_COMBINER_COLOR_ICW, 2);
        *p++ = 0x08010000;
        *p++ = 0x0C200000;
        *p++ = R2_M(NV097_SET_COMBINER_COLOR_OCW, 2);
        *p++ = (1u << 13) | (0xCu << 4);  // A . B to R0
        *p++ = 0xC00;
        p = put(p, NV097_SET_COMBINER_FACTOR0, weights);
        p = put(p, NV097_SET_COMBINER_CONTROL, 2 | (1u << 12) | (1u << 16));
    } else {
        *p++ = R2_M(NV097_SET_COMBINER_ALPHA_ICW, 1);
        *p++ = hasAlpha || alphaAll ? 0x18301010 : 0x30301010;
        p = put(p, NV097_SET_COMBINER_ALPHA_OCW, 0xC00);
        p = put(p, NV097_SET_COMBINER_COLOR_ICW, alphaAll ? 0x18200000 : 0x08200000);
        p = put(p, NV097_SET_COMBINER_COLOR_OCW, 0xC00);
        p = put(p, NV097_SET_COMBINER_CONTROL, 1 | (1u << 12) | (1u << 16));
    }
    *p++ = R2_M(NV097_SET_COMBINER_SPECULAR_FOG_CW0, 2);
    *p++ = 0x0000000C;
    *p++ = 0x00001C80;
    // vertex program: at the end of the program memory
    const u32 slot = kVpSlots - codeLength;
    for (int i = 0; i < s_vps.count; i++)
        if (s_vps.list[i]->at >= 0 && s_vps.list[i]->at + s_vps.list[i]->length > int(slot)) s_vps.list[i]->at = -1;
    p = put(p, NV097_SET_TRANSFORM_PROGRAM_LOAD, slot);
    *p++ = R2_M(NV097_SET_TRANSFORM_PROGRAM, 4 * codeLength);
    memcpy(p, code, 16 * codeLength), p += 4 * codeLength;
    p = put(p, NV097_SET_TRANSFORM_PROGRAM_START, slot);
    *p++ = R2_M(NV097_SET_VERTEX_DATA_ARRAY_FORMAT, 16);
    for (int i = 0; i < 16; i++) *p++ = i == 0 || i == 9 ? 2u | (2u << 4) | (16u << 8) : 2u;
    p = put(p, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_QUADS);
    *p++ = R2_MN(NV097_INLINE_ARRAY, 16);
    const float u0 = x0 * s_scaleX, v0 = y0 * s_scaleY, u1 = (x0 + int(w)) * s_scaleX, v1 = (y0 + int(h)) * s_scaleY;
    const float qt = float(row), qb = float(row + dh);
    const float q[4][4] = {{0, qt, u0, v0}, {float(dw), qt, u1, v0}, {float(dw), qb, u1, v1}, {0, qb, u0, v1}};
    memcpy(p, q, sizeof q), p += 16;
    p = put(p, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END);
    p = put(p, NV097_WAIT_FOR_IDLE, 0);
    commit(p);
    setTarget();
    s_rc = nullptr;
    s_vp = nullptr;
    s_load = &s_noLoader;
    memset(s_lastFormat, 0xFF, sizeof s_lastFormat);
    unbind();
    s_dirty = kDAll;
}

void copy(u32 v) {
    const u32 tl = s_bp[0x49], wh = s_bp[0x4A];
    const u32 w = (wh & 0x3FF) + 1, h = bits(wh, 10, 10) + 1;
    const int x0 = int(tl & 0x3FF) + s_boxX, y0 = int(bits(tl, 10, 10)) + s_boxY + s_shiftY;  // on the screen
    s_passFresh = true;
    const bool clear = v & 0x800;
    if (s_tracing) logf("draw", "copy %X from %d,%d %ux%u to %08X, clip %d to %d, scissor %X %X, screen shifted %d", v, x0, y0, w, h, (s_bp[0x4B] & 0xFFFFFF) << 5, s_clipTop, s_clipBottom, s_bp[0x20], s_bp[0x21], s_shiftY);
    const int py0 = std::clamp(int(y0 * s_scaleY), 0, s_height), py1 = std::clamp(int((y0 + int(h)) * s_scaleY), 0, s_height);
    if (v & 0x4000) {
        const u32 dest = (s_bp[0x4B] & 0xFFFFFF) << 5, stride = (s_bp[0x4D] & 0x3FF) * 32;
        u32 line = 0, lines = 0;
        if (viLocateCopy(dest, stride, line, lines)) {
            // where the picture belongs: the frame buffer's lines, in the middle of the screen
            const int margin = ((480 - int(std::min(lines, 480u))) / 2 + 1) & ~1;
            s_nextShiftY = int(line) + margin - (y0 - s_shiftY);
            // reaching the bottom completes the frame, and so does a second copy to the top
            const bool completes = line + h >= lines || (line == 0 && s_topCopied);
            if (line == 0) s_topCopied = true;
            s_shownTop = std::min(s_shownTop, py0);
            s_shownBottom = std::max(s_shownBottom, py1);
            if (completes) return endFrame();
            // Copies of one height overlap when they are higher than their share of the screen, and
            // the next one's rows win: the front end draws lines 224 and 225 in both its passes
            const u32 rest = lines - (line + h);
            const int keep = rest <= h ? std::max(py0, py1 - int((h - rest) * s_scaleY)) : py1;
            // the rows the next passes draw start clear
            endBatch();
            const u32 z = s_bp[0x51] & 0xFFFFFF, mask = clearMask();
            if (clear && s_drawnTop < py0) clearRect(0, s_drawnTop, s_width, py0, mask, clearColor(), z);
            if (clear && s_drawnBottom > keep) clearRect(0, keep, s_width, s_drawnBottom, mask, clearColor(), z);
            s_drawnTop = 0x7FFF, s_drawnBottom = -1;
            if (s_doneBottom > s_doneTop) s_doneTop = std::min(s_doneTop, py0), s_doneBottom = std::max(s_doneBottom, keep);
            else s_doneTop = py0, s_doneBottom = keep;
            s_dirty |= kDScissor;
            return;
        }
    } else {
        copyToTexture(v, x0, y0, w, h);
    }
    if (clear) {
        int t = py0, b = py1;
        if (s_doneBottom > s_doneTop) {  // rows a finished pass holds stay as they are
            if (t >= s_doneTop && t < s_doneBottom) t = s_doneBottom;
            if (b > s_doneTop && b <= s_doneBottom) b = s_doneTop;
        }
        if (b > t) clearRect(int(x0 * s_scaleX), t, int((x0 + int(w)) * s_scaleX), b, clearMask(), clearColor(), s_bp[0x51] & 0xFFFFFF);
    }
}

// --- the stream -----------------------------------------------------------------------------------
void bp(u32 raw) {
    const u32 reg = raw >> 24;
    if (reg == 0xFE) {
        s_bpMask = raw & 0xFFFFFF;
        return;
    }
    const u32 v = (s_bp[reg] & ~s_bpMask) | (raw & s_bpMask);
    s_bpMask = 0xFFFFFF;
    if (reg >= 0xE0 && reg < 0xE8) {
        s_bp[reg] = v;
        const u32 r = (reg - 0xE0) >> 1;
        if (!set((v & 0x800000 ? s_konst : s_tevReg)[r][reg & 1], v)) return;
        s_dirty |= kDTevConst;
        if (!(v & 0x800000)) {
            const u32* c = s_tevReg[r];
            const bool color = (c[0] | c[1] | (c[1] >> 12)) & 0x400, alpha = (c[0] >> 12) & 0x400;
            const u8 n = u8((s_negative & ~(0x11u << r)) | (u32(color) << r) | (u32(alpha) << (4 + r)));
            if (n != s_negative) s_negative = n, s_dirty |= kDTev;
        }
        return;
    }
    if (reg == 0x52) return copy(v);
    if (reg == 0x65) {
        texTlutLoad(v & 0x3FF, (s_bp[0x64] & 0x1FFFFF) << 5, bits(v, 10, 11) * 16);
        unbind();
        s_dirty |= kDTex;
        return;
    }
    const u32 was = s_bp[reg];
    if (was == v) return;
    s_bp[reg] = v;
    switch (reg >> 4) {
    case 0x0:
        if (reg == 0) s_dirty |= ((was ^ v) & 0x3C00 ? kDTev : 0) | ((was ^ v) & 0xC000 ? kDPixel : 0) | ((was ^ v) & 0x80000 ? kDProj : 0);
        break;
    case 0x2:
        if (reg <= 0x21) s_dirty |= kDScissor;
        else if (reg == 0x22) s_dirty |= kDLine;
        else if (reg >= 0x28) s_dirty |= kDTev;
        break;
    case 0x4:
        if (reg <= 0x43) s_dirty |= kDPixel;
        break;
    case 0x5:
        if (reg == 0x59) s_boxX = s32(2 * (v & 0x3FF)) - s_bias, s_boxY = s32(2 * bits(v, 10, 10)) - s_bias;
        break;
    case 0x8: case 0x9: case 0xA: case 0xB:
        s_dirty |= kDTex;
        if (((reg & 0xDC) == 0x88) && bits(was, 20, 4) != bits(v, 20, 4)) s_dirty |= kDTev, s_tevTex = true;
        if (((reg & 0xDC) == 0x94) && (isDepthCopy(was) != isDepthCopy(v) || texHoled(was) != texHoled(v))) s_dirty |= kDTev, s_tevTex = true;
        break;
    case 0xC: case 0xD: s_dirty |= kDTev; break;
    case 0xE:
        if (reg >= 0xEE) s_dirty |= kDFog;
        break;
    case 0xF:
        if (reg <= 0xF2) s_dirty |= kDFog;
        else if (reg == 0xF3) s_dirty |= kDPixel;
        else if (reg >= 0xF6 && reg <= 0xFD) s_dirty |= kDTev | kDTevConst;
        break;
    }
}

const u8* s_xfArray[4];  // the arrays that XF is loaded from (CP arrays 12..15)
u32 s_xfStride[4] = {4, 4, 4, 4};

[[gnu::noinline]] void cp(u32 reg, u32 v) {
    s_sizer.cp(u8(reg), v);
    const u32 was = s_cp[reg];
    if (was == v) return;
    s_cp[reg] = v;
    switch (reg >> 4) {
    case 5: case 6: s_dirty |= kDFormat; break;
    case 7: case 8: case 9:
        if ((reg & 7) == s_vatIndex) s_dirty |= kDFormat;
        break;
    case 0xA:
        if (reg == 0xA0 && s_ground.has(was & 0x03FFFFFF) != s_ground.has(v & 0x03FFFFFF)) s_dirty |= kDFormat;
        if (reg < 0xAC) s_array[reg - 0xA0] = physPtr(v & 0x03FFFFFF, 1);
        else s_xfArray[reg - 0xAC] = physPtr(v & 0x03FFFFFF, 1);
        break;
    case 0xB:
        if (reg < 0xBC) s_arrayStride[reg - 0xB0] = v & 0xFF;
        else s_xfStride[reg - 0xBC] = v & 0xFF ? v & 0xFF : 4;
        break;
    }
}

void xf(u32 at, const u8* d, u32 n) {
    if (at + n <= 0x100) {  // matrix rows, nearly always whole ones
        const u32 rows = ((2u << ((at + n - 1) >> 2 & 31)) - 1) & ~((1u << (at >> 2 & 31)) - 1);
        if (!((at ^ (at + n - 1)) & 0x80)) {
            u32 change = 0;
            Word* w = &s_xf[at];
            for (; n >= 4; n -= 4, w += 4, d += 16) {
                const u32 a = gxBe32(d), b = gxBe32(d + 4), c = gxBe32(d + 8), e = gxBe32(d + 12);
                change |= (w[0].u ^ a) | (w[1].u ^ b) | (w[2].u ^ c) | (w[3].u ^ e);
                w[0].u = a, w[1].u = b, w[2].u = c, w[3].u = e;
            }
            for (; n; n--, w++, d += 4) {
                const u32 v = gxBe32(d);
                change |= w->u ^ v;
                w->u = v;
            }
            if (change) s_mtxDirty[at >> 7] |= rows, s_dirty |= kDMtx;
            return;
        }
    }
    for (; n; n--, at++, d += 4) {
        const u32 v = gxBe32(d);
        if (at < 0x680) {
            if (!set(s_xf[at].u, v)) continue;
            if (at < 0x100) s_mtxDirty[at >> 7] |= 1u << (at >> 2 & 31), s_dirty |= kDMtx;
            else if (at >= 0x400 && at < 0x460) s_nrmDirty |= 1u << ((at - 0x400) / 3), s_dirty |= kDMtx;
            else if (at >= 0x500 && at < 0x600) s_dirty |= kDPost;
            else if (at >= 0x600) s_dirty |= kDLight, s_lightNew |= 1u << (at >> 4 & 7), s_lightSend |= 1u << (at >> 4 & 7);
        } else if (at >= 0x1000 && at < 0x1060) {
            const u32 r = at - 0x1000;
            if (!set(s_xr[r].u, v)) continue;
            if (r == 0x09 || (r >= 0x0E && r <= 0x12)) s_dirty |= kDVp;
            else if (r >= 0x0A && r <= 0x0D) s_dirty |= kDChan;
            else if (r == 0x18 || r == 0x19) s_dirty |= kDVp | kDMisc;
            else if (r >= 0x1A && r <= 0x26) s_dirty |= kDProj;
            else if (r >= 0x40 && r < 0x48) s_dirty |= kDVp | kDFormat;
            else if (r >= 0x50 && r < 0x58) s_dirty |= kDVp | kDPost;
        }
    }
}

// Whether a write of a BP register does something even when it changes nothing
bool bpActs(u32 reg) { return reg == 0x52 || reg == 0x65 || reg == 0xFE || gxSyncReg(u8(reg)); }

[[gnu::noinline]] void bpCommand(const u8* p, u32 raw, bool inList) {
    const u32 reg = raw >> 24;
    s_bpLast[reg] = s_bpMask == 0xFFFFFF && !bpActs(reg) ? raw : ~raw;
    if (gxSyncReg(u8(reg))) [[unlikely]] gxRunnerCommand(p, inList);
    bp(raw);
}

// The command stream (GxRunner). Tens of thousands a frame, half of them for nothing: those are out first.
size_t run(const u8* const from, size_t size, bool inList) {
    const u8 *p = from, *const end = from + size;
    while (p < end) {
        const u32 op = *p;
        const size_t left = size_t(end - p);
        if (op == 0x61) {
            if (left < 5) break;
            const u32 raw = gxBe32(p + 1);
            if (raw != s_bpLast[raw >> 24] || s_bpMask != 0xFFFFFF) bpCommand(p, raw, inList);
            p += 5;
        } else if (op >= 0x80) {
            if (op >= 0xC0) {
                p++;
                continue;
            }
            const size_t n = s_sizer.length(p, left);
            if (!n || n > left) break;
            if (!s_skipDraws) draw(p, u32(n));
            p += n;
        } else if (op == 0x10) {
            if (left < 5) break;
            const u32 n = gxBe16(p + 1) + 1;
            if (left < 5 + 4 * n) break;
            xf(gxBe16(p + 3), p + 5, n);
            p += 5 + 4 * n;
        } else if (op == 0x08) {
            if (left < 6) break;
            const u32 v = gxBe32(p + 2);
            if (s_cp[p[1]] != v) cp(p[1], v);
            p += 6;
        } else if (op == 0x40) {
            if (left < 9) break;
            gxRunnerCommand(p, inList);
            p += 9;
        } else if ((op & 0xE7) == 0x20) {  // XF from arrays 12..15
            if (left < 5) break;
            const u32 a = (op - 0x20) >> 3, w = gxBe16(p + 3);
            if (const u8* base = s_xfArray[a]) xf(w & 0xFFF, base + gxBe16(p + 1) * s_xfStride[a], (w >> 12) + 1);
            p += 5;
        } else {
            p++;  // NOP, or nothing we know
            while (end - p >= 4 && !load32(p)) p += 4;  // (the padding of a burst)
        }
    }
    return size_t(p - from);
}

void initState() {
    u32* p = reserve(120);
    p = put(p, NV097_SET_CONTROL0, 0x00100001);  // perspective textures, depth not by w
    p = put(p, NV097_SET_SPECULAR_ENABLE, 1);
    p = put(p, NV097_SET_LIGHT_CONTROL, 0x00020001);
    p = put(p, NV097_SET_FOG_GEN_MODE, NV097_SET_FOG_GEN_MODE_V_FOG_X);
    p = put(p, NV097_SET_FRONT_FACE, NV097_SET_FRONT_FACE_V_CW);
    p = put(p, NV097_SET_DITHER_ENABLE, r2gpu_cfg.bytesPerPixel == 2);
    p = put(p, NV097_SET_STENCIL_TEST_ENABLE, 0);
    p = put(p, NV097_SET_WINDOW_CLIP_TYPE, 0);
    p = put(p, NV097_SET_SHADER_OTHER_STAGE_INPUT, 0);
    p = put(p, NV097_SET_ZMIN_MAX_CONTROL, 1);  // near and far planes clip
    p = put(p, NV097_SET_SHADE_MODEL, NV097_SET_SHADE_MODEL_SMOOTH);
    *p++ = R2_M(NV097_SET_TRANSFORM_EXECUTION_MODE, 2);
    *p++ = 2 | 4;  // program, all constants
    *p++ = 0;
    p = constants(p, kCOne, 1);
    for (const float f : {0.f, 1.f, 0.5f, -1.f}) p = putf(p, f);
    for (int u = 0; u < 4; u++) p = put(p, NV097_SET_TEXTURE_CONTROL0 + 64 * u, 0);
    p = put(p, 0x1E6C, 4);  // SET_SHADOW_DEPTH_FUNC: the shadow map's depth > the fragment's (R)
    commit(p);
}

// --- the heightmap terrain (ground_xbox.h) -----------------------------------------------------------
// the numbers of a piece's vertices, as one strip: its rows, with nothing drawn from one to the next
u32* pieceElements(u32* o, const GroundPiece& g) {
    const u32 n = g.squares + 1;
    u32 a = g.first;
    for (u32 r = 0; r < g.squares; r++) {
        u32 pair = a | (a + g.stride) << 16;
        if (r) *o = (*(o - 1) >> 16) | a << 16, o++;
        for (u32 i = 0; i < n; i++, pair += 0x10001) *o++ = pair;
        a += g.stride;
    }
    return o;
}
inline u32 pieceWords(const GroundPiece& g) { return g.squares * (g.squares + 2u) - 1; }

// The units whose texture is a piece's own (map 0), and whether another place, format and number of levels is all that is new to them
struct PieceUnits {
    u32 unit[4], count = 0;
    void find() {
        count = 0;
        for (u32 u = 0; u < s_rc->units; u++)
            if (!s_rc->unit[u].map) unit[count++] = u;
    }
    bool take(const Tex& t) const {
        for (u32 i = 0; i < count; i++) {
            const Tex& b = s_boundCopy[unit[i]];
            if (t.pitchReg != b.pitchReg || t.rect != b.rect || t.palette != b.palette || (t.levels > 1) != (b.levels > 1) || t.hole != b.hole || t.su != b.su || t.sv != b.sv) return false;
        }
        return true;
    }
};

}  // namespace

// --- meshes without the command stream (mesh_xbox.h) ---------------------------------------------------
void meshArrays(const MeshArrays& a) {
    static const u8 kArray[4] = {0, 1, 2, 4};
    for (u32 i = 0; i < 4; i++) {
        if (!a.addr[i]) continue;
        const u32 n = kArray[i], at = a.addr[i] & 0x3FFFFFFF;
        if (s_cp[0xA0 | n] != at) cp(0xA0 | n, at);
        if (s_cp[0xB0 | n] != a.stride[i]) cp(0xB0 | n, a.stride[i]);
    }
}
void meshRows(u32 at, const float* from, u32 n) {
    const Word* d = reinterpret_cast<const Word*>(from);
    Word* w = &s_xf[at];
    u32 rows = 0;
    for (u32 r = at >> 2; n; n -= 4, w += 4, d += 4, r++) {
        const u32 a = d[0].u, b = d[1].u, c = d[2].u, e = d[3].u;
        if (!((w[0].u ^ a) | (w[1].u ^ b) | (w[2].u ^ c) | (w[3].u ^ e))) continue;
        w[0].u = a, w[1].u = b, w[2].u = c, w[3].u = e;
        rows = 1u << (r & 31);
        s_mtxDirty[r >> 5] |= rows;
    }
    if (rows) s_dirty |= kDMtx;
}
void meshNormals(u32 row, const float* from, float scale) {
    if (row > 29) return;
    Word* w = &s_xf[0x400 + 3 * row];
    for (u32 r = 0; r < 3; r++, w += 3, from += 3) {
        Word a, b, c;
        a.f = from[0] * scale, b.f = from[1] * scale, c.f = from[2] * scale;
        if (!((w[0].u ^ a.u) | (w[1].u ^ b.u) | (w[2].u ^ c.u))) continue;
        w[0] = a, w[1] = b, w[2] = c;
        s_nrmDirty |= 1u << (row + r), s_dirty |= kDMtx;
    }
}
void konst(u32 number, u32 rgba) {
    bp(0xE0000000 | number << 25 | 0x800000 | (rgba & 255) << 12 | rgba >> 24);
    bp(0xE1000000 | number << 25 | 0x800000 | (rgba >> 16 & 255) << 12 | (rgba >> 8 & 255));
}
// A list with the state of the draw before but for its place (a field's rocks, the ground's tiles, a fleet's
// hulls). False: it is not that simple
static bool drawAgain(u32 addr, u32 size) {
    const u32 d = s_dirty;
    if (d & ~(kDMtx | kDTevConst) || s_passes != 1 || s_running || s_open || s_listFresh || s_passFresh || s_skipDraws || s_tracing) return false;
    if (s_bp[0] & 0x80000 || bits(s_bp[0], 14, 2) == 3 || s_clipBottom <= s_clipTop) return false;
    if (d && s_wide && (s_toTexture || s_xr[0x26].u & 1 || s_widening.x != 1.f)) return false;  // (see widen)
    u32 bases = 0;
    for (u32 m = s_load->arrays; m; m &= m - 1) {
        const u32 a = u32(__builtin_ctz(m));
        bases = (bases << 5 | bases >> 27) + (s_cp[0xA0 + a] & 0x03FFFFFF) + (s_arrayStride[a] << 26);
    }
    for (int i = s_listBuckets[(addr >> 5 ^ addr >> 15) & (kListBuckets - 1)]; i >= 0; i = s_lists[i].next) {
        List& e = s_lists[i];
        if (e.addr != addr || e.size != size || e.loader != s_load->id || e.bases != bases) continue;
        if (e.lastUse != u32(s_frames)) return false;  // (the first time in a frame its memory is looked at)
        if (d & kDMtx) flushMatrices();
        if (d & kDTevConst) tevConstants();
        s_dirty = 0;
        s_lastCulled = false;
        if (s_load->normal) s_lastNormal = e.normal;
        if (e.numbered) s_ground.bound = 0;
        s_draws += e.draws, s_verts += e.verts, s_listStats.calls++, s_batches++;
        s_vertWork += e.verts * s_vp->length, s_listWork += e.verts * s_vp->length;
        sendList(e.cmd, e.cmdWords);
        return true;
    }
    return false;
}
void meshList(u32 addr, u32 size) {
    if (drawAgain(addr, size)) return;
    const u8* const p = physPtr(addr, size);
    if (p && size && !drawList(addr, p, size)) run(p, size, true);
}


// --- looks ----------------------------------------------------------------------------------------
// Most models share their materials with others, and have them for many frames. What a material came to on the chip, words
// and all, is kept; the next time neither the game sets it up (some thousand instructions and forty commands) nor is it
// worked out here. The registers then are not what the chip is set to: they stay as the game left them, and after the
// meshes everything a look touches counts as changed.
namespace {
struct Look {
    u64 key;          // 0: gone
    s16 next;
    bool good;        // false: more passes than one, drawn the long way
    bool lasting;     // for other frames as well
    u8 vat, posts, bucket;
    u16 part, wanted;
    u8 post[8][2];    // rows of matrices after the coordinates' that the game sets for a frame: to which constant, from which row
    u32 at, count;    // s_lookWords
    RcProgram* rc;
    VpProgram* vp;
    Loader* load;
    u32 loader, vpAt, rcs, vps;
    u32 frame, drops;  // when its textures were looked at
    u32 rows[2];       // matrix rows in it
    u32 tev[4][2], konst[2][2], weather[2][2];  // the registers its constants were made from
    u32 color, alpha1;  // konst 0, and what konst 1 has for alpha where that differs from the material's
    float scale;
    Tex copy[4];
    Bound bound[4];
    u32 hole[4];
    u8 palettes;      // units with one
    Tlut palette[4];
};
constexpr u32 kLooks = 320, kLookWords = 40 * 1024, kLookMost = 640;
Look s_looks[kLooks];
u32 s_lookWords[kLookWords];
s16 s_lookBuckets[256];
u32 s_lookCount = 0, s_lookNext = 0;
u32 s_lookColor = 0, s_lookAlpha1 = 0, s_lookWeather[2][2];  // the constants that the chip has with s_lookSet

s16 s_lookOrder[kLooks], s_lookFree = -1;  // from the oldest to the newest, in a ring, as their words lie; those not in use, by next
u32 s_lookOldest = 0;

void lookNewest(int i) { s_lookOrder[(s_lookOldest + s_lookCount++) % kLooks] = s16(i); }
int lookOldest() {  // takes it out of the ring
    const int i = s_lookOrder[s_lookOldest];
    s_lookOldest = (s_lookOldest + 1) % kLooks, s_lookCount--;
    return i;
}
void lookDrop(int i) {
    s16* p = &s_lookBuckets[s_looks[i].bucket];
    while (*p != i) p = &s_looks[*p].next;
    *p = s_looks[i].next;
    if (s_lookSet == &s_looks[i]) s_lookSet = nullptr;
    s_looks[i].key = 0, s_looks[i].next = s_lookFree, s_lookFree = s16(i);
}
bool lookPlace(u32 n, u32& at) {  // behind the newest, without reaching the oldest
    if (!s_lookCount) s_lookNext = 0;
    const u32 tail = s_lookCount ? s_looks[s_lookOrder[s_lookOldest]].at : 0;
    if (s_lookCount && s_lookNext <= tail) {
        if (s_lookNext + n >= tail) return false;
    } else if (s_lookNext + n > kLookWords) {
        if (n >= tail) return false;
        s_lookNext = 0;
    }
    at = s_lookNext, s_lookNext += n;
    return true;
}
// The oldest goes, or, while it is in use, on as the newest (moved: how many have so far)
void lookAway(u32& moved) {
    static u32 words[kLookMost];
    const int i = lookOldest();
    Look& l = s_looks[i];
    if (l.good && l.key && u32(s_frames) - l.frame <= 1 && moved < 24) {
        moved++;
        memcpy(words, s_lookWords + l.at, 4 * l.count);
        if (lookPlace(l.count, l.at)) {
            memcpy(s_lookWords + l.at, words, 4 * l.count);
            return lookNewest(i);
        }
    }
    lookDrop(i);
}
u32 lookRoom(u32 n) {
    u32 at = 0;
    for (u32 moved = 0; !lookPlace(n, at);) lookAway(moved);
    return at;
}
int lookSlot() {
    for (u32 moved = 0; s_lookFree < 0;) lookAway(moved);
    const int i = s_lookFree;
    s_lookFree = s_looks[i].next;
    return i;
}
void looksInit() {
    memset(s_lookBuckets, 0xFF, sizeof s_lookBuckets);
    for (u32 i = 0; i < kLooks; i++) s_looks[i].next = i + 1 < kLooks ? s16(i + 1) : s16(-1);
    s_lookFree = 0;
}
// Whether its textures are still what and where they were (and this frame uses them)
bool lookTextures(Look& l) {
    if (!l.lasting) return false;
    for (u32 u = 0; u < l.rc->units; u++) {
        const u32* r = l.bound[u].regs;
        const u32 levels = bits(r[0], 5, 2) && bits(r[1], 8, 8) > 0 ? (bits(r[1], 8, 8) + 15) / 16 + 1 : 1;
        const Tex *t = l.palettes >> u & 1 ? texGetWith(l.palette[u], r[2], r[3], r[4], levels) : texGet(r[2], r[3], r[4], levels), &c = l.copy[u];
        if (!t) t = texWhite();
        if (!t || t->offset != c.offset || t->format != c.format || t->pitchReg != c.pitchReg || t->rect != c.rect || t->hole != c.hole || t->palette != c.palette) return false;
    }
    l.frame = u32(s_frames), l.drops = g_texDrops;
    return true;
}
}  // namespace

u64 lookAmbient(u64 h, u32 vat, u32 lights) {
    if (s_lightNew) lightsLook();
    const auto mix = [&](u32 v) { h = (h << 5 | h >> 59) * 0x85EBCA77C2B2AE3Dull + v; };
    u32 f = 0;
    for (u32 l = 0; l < 8; l++)
        if (lights >> l & 1) f |= u32(s_lightFlags[l]) << 2 * l;
    mix(f);
    mix((s_bp[0x43] & 7) | bits(s_bp[0xF1], 21, 3) << 3 | (s_bp[0x41] & 0x18) << 8 | (s_xr[0x12].u & 1) << 16 | u32(s_negative) << 20);
    mix(s_sizer.vcdLo), mix(s_sizer.vcdHi), mix(s_sizer.vatA[vat]), mix(s_sizer.vatB[vat]), mix(s_sizer.vatC[vat] ^ vat);
    return h;
}
bool lookStart(u64 key, float& scale, u32& wanted, u32 color, const Shine& shine, u32 shadow, u32 alpha1) {
    if (s_lookFree < 0 && !s_lookCount) looksInit();
    int i = s_lookBuckets[u32(key >> 40) & 255];
    while (i >= 0 && s_looks[i].key != key) i = s_looks[i].next;
    if (i < 0) return false;
    Look& l = s_looks[i];
    if (!l.good || s_dirty & kDFog || s_passFresh || s_skipDraws || s_tracing || s_bp[0] & 0x80000) return false;
    if (l.rcs != l.rc->serial || l.vps != l.vp->serial || l.loader != l.load->id || ((l.frame != u32(s_frames) || l.drops != g_texDrops) && !lookTextures(l))) {
        l.key = 0;
        return false;
    }
    if (s_running) runEnd();
    endBatch();
    if (s_dirty & kDMtx && ((s_mtxDirty[0] & l.rows[0]) | (s_mtxDirty[1] & l.rows[1]))) flushMatrices();
    s_lookLater = (s_dirty & kDLook) | kDLook;
    s_dirty &= ~kDLook;
    if (s_lookSet != &l) {
        sendList(s_lookWords + l.at, l.count);
        if (l.vp->at != s16(l.vpAt)) uploadVp(l.vp);
        s_lookSet = &l;
        s_lookColor = l.color, s_lookAlpha1 = l.alpha1, memcpy(s_lookWeather, l.weather, sizeof s_lookWeather);
    }
    s_rc = l.rc;
    l.rc->used = l.vp->used = l.load->used = true;
    memcpy(s_hole, l.hole, sizeof s_hole);
    if (color != s_lookColor || alpha1 != s_lookAlpha1 || !sameWords(s_lookWeather, reinterpret_cast<const u32(&)[2][2]>(s_konst[2]))) {  // what differs from mesh to mesh and by and by
        static u32 tev[4][2], konst[4][2];
        memcpy(tev, s_tevReg, sizeof tev), memcpy(konst, s_konst, sizeof konst);
        memcpy(s_tevReg, l.tev, sizeof tev), memcpy(s_konst, l.konst, sizeof l.konst);
        s_konst[0][0] = (color & 255) << 12 | color >> 24, s_konst[0][1] = (color >> 16 & 255) << 12 | (color >> 8 & 255);
        if (alpha1 < 256) s_konst[1][0] = (s_konst[1][0] & ~0xFF000u) | alpha1 << 12;
        tevConstants();
        memcpy(s_tevReg, tev, sizeof tev), memcpy(s_konst, konst, sizeof konst);
        s_lookColor = color, s_lookAlpha1 = alpha1, memcpy(s_lookWeather, s_konst[2], sizeof s_lookWeather);
    }
    for (u32 k = 0; k < l.posts; k++) {
        if (l.post[k][1] == 15) {  // (of fn_7FD3CBEC's, how far from the sun)
            const u8* const from = g_base + shadow + 0x90;
            u32* p = constants(reserve(3 + 8), l.post[k][0], 2);
            for (u32 i = 0; i < 12; i++)
                if (i < 4 || i > 7) *p++ = gxBe32(from + 4 * i);
            commit(p);
            continue;
        }
        u32* p = constants(reserve(3 + 12), l.post[k][0], 3);
        if (const u32 row = l.post[k][1]; row == 0 || row == 9) {  // (fn_7FD3C470)
            const float half = row ? .5f * shine.texel : 0.f;
            const float* const t = shine.turn;
            const float m[12] = {t[0] * shine.scale - half, t[1] * shine.scale, t[2] * shine.scale, .5f - half,
                                 t[3] * shine.scale, t[4] * shine.scale + half, t[5] * shine.scale, .5f - half, 0.f, 0.f, 0.f, 1.f};
            memcpy(p, m, sizeof m);
            commit(p + 12);
            continue;
        }
        if (l.post[k][1] == 18) {  // (fn_7FD3CBEC)
            const u8* const from = g_base + shadow + 0x30;
            for (u32 i = 0; i < 12; i++) *p++ = gxBe32(from + 4 * i);
            commit(p);
            continue;
        }
        for (u32 r = 0; r < 3; r++, p += 4) memcpy(p, &s_xf[0x500 + 4 * ((l.post[k][1] + r) & 63)], 16);
        commit(p);
    }
    s_vp = l.vp, s_load = l.load, s_part = l.part, s_pass = 0, s_passes = 1, s_vatIndex = l.vat;
    memcpy(s_boundCopy, l.copy, sizeof s_boundCopy);
    memcpy(s_bound, l.bound, sizeof s_bound);
    memcpy(s_lastFormat, l.load->fmt, sizeof s_lastFormat);
    scale = l.scale, wanted = l.wanted;
    s_look = &l;
    return true;
}
void lookEnd() {
    if (!s_look) return;
    s_dirty |= s_lookLater;
    for (u32 u = 0, m = s_look->palettes; m; u++, m >>= 1)
        if (m & 1) s_bound[u].regs[0] = ~0u;  // (what the game has loaded there may be another)
    if (s_look->rows[0] | s_look->rows[1]) s_mtxDirty[0] |= s_look->rows[0], s_mtxDirty[1] |= s_look->rows[1], s_dirty |= kDMtx;
    s_look = nullptr;
}
// After a material was set up the long way, before its first mesh (list: its commands) is drawn
void lookMake(u64 key, float scale, u32 wanted, u32 color, u32 list, u32 alpha1) {
    if (s_look || s_skipDraws || s_tracing) return;
    const u8* p = physPtr(list, 1);
    if (!p || *p < 0x80 || *p >= 0xC0) return;
    for (int i = s_lookBuckets[u32(key >> 40) & 255]; i >= 0; i = s_looks[i].next)
        if (s_looks[i].key == key && !s_looks[i].good) return;  // (that one cannot be kept)
    const int slot = lookSlot();
    Look& l = s_looks[slot];
    l.at = l.count = 0, l.frame = u32(s_frames);
    l.key = key, l.good = l.lasting = false, l.scale = scale, l.wanted = u16(wanted), l.vat = *p & 7;
    if (s_passFresh) choosePlace();
    if (s_running) runEnd();
    endBatch();
    toPass(0);
    if (s_vatIndex != l.vat) s_vatIndex = l.vat, s_dirty |= kDFormat;
    flushAll();
    l.bucket = u8(key >> 40);
    l.next = s_lookBuckets[l.bucket], s_lookBuckets[l.bucket] = s16(slot);
    struct Newest {  // (in the end: its words are to lie where the ring says)
        int slot;
        ~Newest() {
            if (!s_looks[slot].count) s_looks[slot].at = s_lookNext;
            lookNewest(slot);
        }
    } newest{slot};
    if (s_passes != 1 || s_dirty || s_load->ground || s_bp[0] & 0x80000) return;
    // once more, all of it
    static u32 words[2048];
    RcProgram* const rc = s_rc;
    VpProgram* const vp = s_vp;
    s_capture = words;
    s_rc = nullptr, s_vp = nullptr;
    unbind();
    memset(s_lastFormat, 0xFF, sizeof s_lastFormat);
    s_dirty = kDLook;
    flushAll();
    l.rows[0] = l.rows[1] = 0, l.posts = l.palettes = 0;
    l.lasting = true;
    u32* q = s_capture;
    s_capture = nullptr;
    const auto rows = [&](u32 row) {
        if (row == 60) return;
        l.lasting &= row < 33;  // (those are the mesh's own; the others may be anything)
        if (row < 33 || row > 57) return;
        q = constants(q, kCMtx + row, 3);
        for (u32 i = 0; i < 12; i++) *q++ = s_xf[4 * row + i].u;
        for (u32 r = row; r < row + 3; r++) l.rows[r >> 5] |= 1u << (r & 31);
    };
    for (u32 u = 0; u < s_rc->units; u++) {
        const VpKey::Unit& k = s_vp->key.unit[u];
        if (k.type != 4) rows(matrixRow(s_rc->unit[u].coord));
        if (k.post) {
            const u32 row = s_xr[0x50 + s_rc->unit[u].coord].u & 63;
            if (row == 27 || row == 30 || row == 0 || row == 9 || row == 18) l.post[l.posts][0] = u8(kCPost + 3 * u), l.post[l.posts++][1] = u8(row);  // (the weather's, the highlights', the shadow's)
            else if (row != 3 && row != 6) l.lasting = false;  // (those never change)
        }
        if (const u32 z = s_rc->unit[u].shadow) {
            const u32 row = s_xr[0x50 + z - 1].u & 63;
            if (z == kFarShadow) l.lasting = false;
            else if (!s_vp->key.depth[u].post) l.lasting = false;
            else if (row != 15) l.lasting = false;
            else l.post[l.posts][0] = u8(kCShadowPost + 2 * u), l.post[l.posts++][1] = u8(row);
            if (z != kFarShadow) rows(matrixRow(z - 1));
        }
        const u32 image0 = s_bound[u].regs[2], fmt = image0 >> 20 & 15;
        if (fmt >= 8 && fmt <= 10) l.palettes |= 1u << u, l.palette[u] = texPalette(s_bound[u].regs[4]);
    }
    const u32 n = u32(q - words);
    if (s_rc != rc || s_vp != vp || s_passes != 1 || n > kLookMost) {
        s_dirty |= kDLook;  // (something has gone for it: as if nothing was known)
        s_rc = nullptr, s_vp = nullptr;
        unbind();
        return;
    }
    s_dirty = 0;
    l.at = lookRoom(n), l.count = n;
    memcpy(s_lookWords + l.at, words, 4 * n);
    l.rc = s_rc, l.vp = s_vp, l.load = s_load, l.loader = s_load->id, l.vpAt = u32(s_vp->at), l.part = s_part;
    l.rcs = s_rc->serial, l.vps = s_vp->serial, l.frame = u32(s_frames), l.drops = g_texDrops;
    memcpy(l.copy, s_boundCopy, sizeof s_boundCopy);
    memcpy(l.bound, s_bound, sizeof s_bound);
    memcpy(l.hole, s_hole, sizeof s_hole);
    memcpy(l.tev, s_tevReg, sizeof l.tev), memcpy(l.konst, s_konst, sizeof l.konst), memcpy(l.weather, s_konst[2], sizeof l.weather);
    l.color = color, l.alpha1 = alpha1;
    l.good = true;
    s_lookSet = &l;
    s_lookColor = l.color, s_lookAlpha1 = l.alpha1, memcpy(s_lookWeather, l.weather, sizeof s_lookWeather);
}

void groundRoom(u32 guest, u32 vertices) {
    runEnd(), endBatch();
    if (s_ground.mapped) {
        r2gpu_wait(r2gpu_fence());
        MmUnmapIoSpace(s_ground.mapped, s_ground.vertices * 2 * sizeof(GroundVertex) + 64);
    }
    s_ground = {};
    s_dirty |= kDFormat;
    if (!guest || vertices < 64 || vertices > 0x10000) return;
    // the caches let go of what they hold of it: from here on it is only written past them
    __asm__ volatile("wbinvd");
    const u32 phys = (g_mem1Phys + (guest & 0x03FFFFFF) + 63) & ~63u;
    u8* const at = static_cast<u8*>(MmMapIoSpace(phys, vertices * 2 * sizeof(GroundVertex) + 64, PAGE_READWRITE | PAGE_WRITECOMBINE));
    if (!at) return logf("gfx", "no addresses for the ground's vertices");
    s_ground.mapped = at;
    s_ground.guest = guest & 0x03FFFFFF, s_ground.bytes = vertices * 33, s_ground.vertices = vertices;
    for (u32 i = 0; i < 2; i++) {
        s_ground.buffer[i] = reinterpret_cast<GroundVertex*>(at) + i * vertices;
        s_ground.phys[i] = phys + i * vertices * sizeof(GroundVertex);
        s_ground.fence[i] = r2gpu_fence();
    }
    logf("gfx", "the ground: room for %u vertices, twice", vertices);
}

float detail() { return s_detail; }
bool groundReady() { return s_ground.mapped; }

GroundVertex* groundStart(u32 guest) {
    if (!s_ground.mapped || !s_ground.has(guest & 0x03FFFFFF)) return nullptr;
    if (s_running) runEnd();
    endBatch();  // (the GPU refuses a fence between BEGIN and END)
    s_ground.fence[s_ground.now] = r2gpu_fence();
    s_ground.now ^= 1;
    r2gpu_wait(s_ground.fence[s_ground.now]);
    u32* p = reserve(2);
    commit(put(p, kBreakVertexCache, 0));
    return s_ground.buffer[s_ground.now];
}

// Where the textures of the ground's squares are, next to each other: looked up in earnest every fourth time
namespace {
struct Square {
    u32 image, like, offset, format, until, drops;  // like: size and palette
};
Square s_squares[1024];
}  // namespace

bool groundDraw(GroundPiece* piece, u32 count, int matrix) {
    if (!count || s_skipDraws || bits(s_bp[0], 14, 2) == 3) return true;
    s_lastCulled = false;
    if (s_passFresh) choosePlace();
    if (s_vatIndex) s_vatIndex = 0, s_dirty |= kDFormat;
    // where a texture lies: 1/64 of it is left at each side
    constexpr float kScale = 0.96875f / 128.f;
    const auto move = [](s32 at) { return (2.f + -0.96875f * float(at * 128)) / 128.f; };
    Word* const m = &s_xf[4 * std::max(matrix, 0)];
    if (matrix >= 0) {
        bp(0x94000000u | piece[0].image);
        m[0].f = kScale, m[1].f = 0.f, m[2].f = 0.f, m[3].f = move(piece[0].column);
        m[4].f = 0.f, m[5].f = 0.f, m[6].f = kScale, m[7].f = move(piece[0].row);
        for (const int r : {matrix, matrix + 1}) s_mtxDirty[r >> 5] |= 1u << (r & 31);
        s_dirty |= kDMtx;
    }
    if (s_dirty && s_wide) widen(nullptr, 0, 0, 0);
    if (s_running) runEnd();
    endBatch();
    toPass(0);
    if (s_dirty) flushState();
    if (!s_load->ground) return false;
    if (s_clipBottom <= s_clipTop) return true;
    groundBind();
    s_drawnTop = std::min(s_drawnTop, s_clipTop);
    s_drawnBottom = std::max(s_drawnBottom, s_clipBottom);
    PieceUnits own;
    u32 image = piece[0].image, verts = 0;
    s32 column = piece[0].column, row = piece[0].row;
    Tex like{};  // what the first pass found for every piece with an offset
    for (int pass = 0;;) {
        if (matrix < 0) {  // they are one strip
            for (u32 i = 0; i < count;) {
                u32 n = 0, words = 0;
                for (; i + n < count && words + pieceWords(piece[i + n]) + 1 < 1800; n++) words += pieceWords(piece[i + n]) + 1;
                words--;
                u32* p = reserve(words + 8);
                p = put(p, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_TRIANGLE_STRIP);
                *p++ = R2_MN(kArrayElement16, words);
                for (u32 k = 0; k < n; k++) {
                    if (k) *p = (piece[i + k].first << 16) | (piece[i + k - 1].first + piece[i + k - 1].stride * piece[i + k - 1].squares + piece[i + k - 1].squares), p++;
                    p = pieceElements(p, piece[i + k]);
                }
                commit(put(p, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END));
                i += n;
                s_batches++;
                if (!pass) verts += 2 * words;
            }
        } else {
            own.find();
            const u32 mode1 = s_bp[0x84], levels = bits(s_bp[0x80], 5, 2) && bits(mode1, 8, 8) > 0 ? (bits(mode1, 8, 8) + 15) / 16 + 1 : 1;
            bool alike = own.count && pass && own.take(like);  // (the first pass has looked the textures up)
            for (u32 i = 0; i < count; i++) {
                GroundPiece& g = piece[i];
                const u32 words = pieceWords(g);
                bool bind = false;
                if (g.image != image && own.count) {
                    s_bp[0x94] = image = g.image;
                    if (!(alike && g.offset)) {
                        const u32 like = s_bp[0x88] ^ s_bp[0x98] << 7 ^ levels << 28;
                        Square& q = s_squares[(image ^ image >> 10) & 1023];
                        if (q.image == image && q.like == like && q.drops == g_texDrops && q.until > u32(s_frames)) {
                            g.offset = q.offset, g.format = q.format;
                        } else {
                            const Tex* t = texGet(s_bp[0x88], image, s_bp[0x98], levels);
                            g.offset = t && own.take(*t) ? t->offset : 0;
                            if (g.offset) g.format = t->format;
                            if (g.offset && texStays(*t)) q = {image, like, t->offset, t->format, u32(s_frames) + 4, g_texDrops};
                        }
                        if (!g.offset) {
                            s_dirty |= kDTex | kDTev, s_tevTex = true;
                            flushState();
                            own.find();
                        }
                    }
                    bind = g.offset;
                } else if (!i && own.count && !pass) {
                    g.offset = s_boundCopy[own.unit[0]].offset, g.format = s_boundCopy[own.unit[0]].format;
                }
                u32* p = reserve(20 + 16 + words + 8);
                if (bind)
                    for (u32 k = 0; k < own.count; k++) {
                        const u32 u = own.unit[k];
                        *p++ = R2_M(NV097_SET_TEXTURE_OFFSET + 64 * u, 2);
                        *p++ = g.offset;
                        *p++ = g.format;
                        const u32 levels = g.format >> 16 & 15;
                        if (levels != s_boundCopy[u].levels) p = put(p, NV097_SET_TEXTURE_CONTROL0 + 64 * u, NV097_SET_TEXTURE_CONTROL0_ENABLE | ((levels - 1) << 8) << 6);
                        s_boundCopy[u].offset = g.offset, s_boundCopy[u].format = g.format, s_boundCopy[u].levels = u8(levels);
                        s_bound[u].regs[3] = s_bp[0x94];
                    }
                if (g.row != row || g.column != column) {
                    column = g.column;
                    m[3].f = move(column);
                    const bool both = g.row != row;
                    if (both) row = g.row, m[7].f = move(row);
                    p = constants(p, kCMtx + u32(matrix), both ? 2 : 1);
                    _mm_storeu_ps(reinterpret_cast<float*>(p), _mm_loadu_ps(&m[0].f));
                    if (both) _mm_storeu_ps(reinterpret_cast<float*>(p + 4), _mm_loadu_ps(&m[4].f));
                    p += both ? 8 : 4;
                }
                p = put(p, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_TRIANGLE_STRIP);
                *p++ = R2_MN(kArrayElement16, words);
                p = pieceElements(p, g);
                commit(put(p, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END));
                if (!pass) verts += 2 * words;
            }
            s_batches += count;
            if (!pass && own.count) like = s_boundCopy[own.unit[0]];
        }
        s_vertWork += verts * s_vp->length;
        if (++pass >= s_passes) break;
        toPass(pass);
        flushState();
    }
    s_draws += count, s_verts += verts;
    s_bpLast[0x94] = 0x94000000u | s_bp[0x94];
    return true;
}

bool init(int, char**, std::string&, const std::string&) {
    R2GpuConfig c{640, 480, 4, 2, 512 * 1024};
    // nxdk's own frame buffer (the boot log) goes once the GPU's buffers are up
    if (const int r = r2gpu_init(&c)) {
        logf("gfx", "the GPU did not start (%d)", r);
        return false;
    }xbox::screenLog(false);
    if (unsigned char* fb = XVideoGetFB()) {
        XVideoSetFB(reinterpret_cast<unsigned char*>(r2gpu_backBuffer()));  // (a physical address)
        MmFreeContiguousMemory(fb);
    }
    g_texBeforeWait = [] { runEnd(), endBatch(); };
    if (!texInit(2 * 1024 * 1024)) {
        logf("gfx", "no memory for textures");
        return false;
    }
    if (!listInit(800 * 1024)) logf("gfx", "no memory to keep display lists");
    memset(s_lastFormat, 0xFF, sizeof s_lastFormat);
    for (u32 i = 0; i < 256; i++) s_bpLast[i] = ~(i << 24);
    s_bp[0x20] = (340 << 12) | 340, s_bp[0x21] = ((340 + 639) << 12) | (340 + 479);
    s_bp[0x41] = 0x18;
    s_wide = xbox::video().widescreen;
    initState();
    setTarget();
    clearRect(0, 0, s_width, s_height, kClearColor | kClearDepth, 0, 0xFFFFFF);
    s_shownTop = s_height, s_shownBottom = 0;
    r2gpu_kick();
    s_ready = true;
    gxSetRunner(run);
    gxSetListSink(drawList);
    return true;
}

void vblank() {
    input::poll();
    static u32 n = 0;
    if (++n % 300 == 0) {
        const TexStats t = texStats();
        static u64 frames = 0;
        const u64 f = s_frames - frames ? s_frames - frames : 1;
        logf("gfx", "display lists a frame: %u called, %u made, %u changed, %u dropped, %u not kept, %u KiB copied; vertices up to %u of %u KiB, commands %u KiB", u32(s_listStats.calls / f), u32(s_listStats.made / f),
             u32(s_listStats.changed / f), u32(s_listStats.dropped / f), u32(s_listStats.loose / f), u32(s_listWordsSent / 256 / f), s_listNext / 256, s_listPoolWords / 256, s_listCmdWords / 256);
        s_listStats = {}, s_listWordsSent = 0;
        logf("gfx", "%u frames in 300 vblanks; a frame: %u draws, %u batches, %u vertices; textures %u of %u KiB, %u entries, %u uploads (%u KiB), %u evicted, %u in place (%u KiB); %u programs, %u combiner setups; vertex programs: %u thousand steps, %u%% for lists",
             u32(s_frames - frames), u32(s_draws / f), u32(s_batches / f), u32(s_verts / f), t.used >> 10, t.pool >> 10, t.entries, t.uploads,
             t.uploadBytes >> 10, t.evictions, t.inPlace, t.inPlaceBytes >> 10, s_vps.count, s_rcs.count, u32(s_vertWork / f / 1000), u32(100 * s_listWork / (s_vertWork + 1)));
        const u64 steps = s_vertWork;
        s_vertWork = s_listWork = 0;
        if (const u32 k = s_time.frames) {
            const u32* n = s_time.length;
            logf("time", "%u frames in 5 s; a frame: CPU %u us (worst %u), waiting for the GPU %u us, idle %u us; GPU %u us (worst %u), busy %u%%; long: 1:%u 2:%u 3:%u 4:%u 5:%u more:%u; drawn while shown %u, nudged %u",
                 k, s_time.work / k, s_time.worst, s_time.wait / k, s_time.rest / k, s_time.gpu / k, s_time.gpuWorst,
                 r2gpu_samples ? 100 * r2gpu_busySamples / r2gpu_samples : 0, n[0] + n[1], n[2], n[3], n[4], n[5], n[6], r2gpu_drawnShown, r2gpu_nudges);
        }
        // what a taller picture would cost: the pixels grow with it, the vertices do not
        logf("gpu", "a frame: %u thousand pixels (%u%% of the screen's), %u thousand vertex program steps, GPU %u us; %u KiB of memory free at the worst moment so far",
             r2gpu_pixelFrames ? r2gpu_pixels / r2gpu_pixelFrames / 1000 : 0, r2gpu_pixelFrames ? r2gpu_pixels / r2gpu_pixelFrames * 100 / (s_width * s_height) : 0, u32(steps / f / 1000),
             u32(u64(r2gpu_samples ? r2gpu_busySamples * 1000ull / f : 0)), xbox::leastFreeKiB());
        r2gpu_pixels = r2gpu_pixelFrames = 0;
        xbox::perfReport(s_time.frames, s_time.work);
        r2gpu_samples = r2gpu_busySamples = 0;
        s_time.gpu = s_time.gpuWorst = 0;
        for (u32& n : s_time.length) n = 0;
        s_time.work = s_time.wait = s_time.rest = s_time.worst = s_time.frames = 0;
        frames = s_frames;
        s_draws = s_batches = s_verts = 0;
    }
}
u64 frames() { return s_frames; }
std::string stats() { return ""; }
bool menuOpen() { return false; }
float displayAspect() { return settings::get().aspect == settings::Aspect::R16_9 ? 16.f / 9.f : 4.f / 3.f; }
bool launcherShowing() { return false; }
void setHudAnchoring(bool on) {
    if (on != s_hudSides) s_hudSides = on, s_dirty |= kDProj | kDScissor;
}
void noteWidenedAspect(float aspect) {
    for (u32 i = 0; i < std::min(s_wideAspectCount, 8u); i++)
        if (std::fabs(s_wideAspects[i] - aspect) < 0.0005f) return;
    s_wideAspects[s_wideAspectCount % 8] = aspect;
    if (s_wideAspectCount < 8) s_wideAspectCount++;
}
void setMenuTiling(bool) {}
GameMouse takeGameMouse() { return {}; }
}  // namespace gfx
}  // namespace rt
