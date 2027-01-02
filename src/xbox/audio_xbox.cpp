// Sound on the original Xbox (audio.cpp's counterpart): the game's stereo blocks (32 kHz, 5 ms each)
// resampled to the 48 kHz of the console's AC97 controller, which reads them from a ring in memory
// by itself, for the analog and the digital output at once. No interrupts: every block says how far
// the ring is filled; should the game fall behind, the controller stops at the end of what there is
// and goes on with the next block.
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#include <algorithm>
#include <cstring>

#include "hw/musyx_dsp.h"
#include "platform_xbox.h"
#include "runtime.h"

namespace rt::audio {
namespace {

constexpr u32 kDesc = 32, kDescFrames = 256, kRing = kDesc * kDescFrames;  // 170 ms
constexpr u32 kAim = 48 * 45, kMost = 48 * 110;                            // frames ahead of the player

struct Descriptor {
    u32 addr;
    u16 samples, control;
};
struct Shared {
    s16 ring[kRing][2];
    Descriptor desc[kDesc];
};
Shared* s_shared = nullptr;
u32 s_write = 0;      // frame of the ring the next sample goes to
bool s_running = false;
u32 s_frac = 0;       // place between the last input samples, 1/65536
s16 s_last[4][2];     // the last input frames
s16 s_table[64][4];   // cubic interpolation, 1/16384
s32 s_smoothLead = kAim;
u32 s_blocks = 0, s_dry = 0, s_dropped = 0, s_leadLow = ~0u, s_leadHigh = 0;

volatile u8& reg8(u32 at) { return *reinterpret_cast<volatile u8*>(0xFEC00000 + at); }
volatile u16& reg16(u32 at) { return *reinterpret_cast<volatile u16*>(0xFEC00000 + at); }
volatile u32& reg32(u32 at) { return *reinterpret_cast<volatile u32*>(0xFEC00000 + at); }

bool waitFor(u32 at, u32 mask, u32 value) {
    for (int i = 0; i < 100; i++) {
        if ((reg32(at) & mask) == value) return true;
        Sleep(1);
    }
    return false;
}

// how far the player is in the ring, frames
u32 playing() {
    for (;;) {
        const u32 at = reg8(0x114), left = reg16(0x118);
        if (reg8(0x114) == at) return ((at & 31) * kDescFrames + kDescFrames - std::min(left / 2, kDescFrames)) % kRing;
    }
}
void filledTo(u32 frame) {  // the descriptors complete before it may be played
    const u32 last = (frame / kDescFrames + kDesc - 1) % kDesc;
    reg8(0x115) = u8(last);
    reg8(0x175) = u8(last);
}

}  // namespace

void init() {
    PHYSICAL_ADDRESS top = 0x03FFFFFF;
    s_shared = static_cast<Shared*>(MmAllocateContiguousMemoryEx(sizeof(Shared), 0, top, 0x1000, PAGE_READWRITE | PAGE_WRITECOMBINE));
    if (!s_shared) return logf("audio", "no memory for the sound buffer");
    const u32 phys = MmGetPhysicalAddress(s_shared);
    memset(s_shared, 0, sizeof *s_shared);
    for (u32 i = 0; i < kDesc; i++) s_shared->desc[i] = {phys + i * kDescFrames * 4, u16(kDescFrames * 2), 0};
    for (int i = 0; i < 64; i++) {  // Catmull-Rom
        const float t = float(i) / 64.f, t2 = t * t, t3 = t2 * t;
        s_table[i][0] = s16(8192.f * (-t3 + 2 * t2 - t));
        s_table[i][2] = s16(8192.f * (-3 * t3 + 4 * t2 + t));
        s_table[i][3] = s16(8192.f * (t3 - t2));
        s_table[i][1] = s16(16384 - s_table[i][0] - s_table[i][2] - s_table[i][3]);
    }
    // (the register dance of nxdk's hal/audio.c)
    reg32(0x12C) &= ~2u;
    Sleep(1);
    reg32(0x12C) |= 2;
    if (!waitFor(0x130, 0x100, 0x100)) logf("audio", "the codec did not get ready");
    for (const u32 at : {0x11Bu, 0x17Bu}) {
        reg8(at) = 0x02;
        for (int i = 0; i < 100 && (reg8(at) & 2); i++) Sleep(1);
    }
    reg8(0x116) = 0xFF;
    reg8(0x176) = 0xFF;
    reg32(0x100) = 0;
    const u32 desc = phys + u32(offsetof(Shared, desc));
    reg32(0x110) = desc;
    reg32(0x170) = desc;
    logf("audio", "AC97 output: 48000 Hz, codec status %08X", reg32(0x130));
}

// for good: the console is about to start again
void stop() {
    s_shared = nullptr;
    for (const u32 at : {0x11Bu, 0x17Bu}) {
        reg8(at) = 0x02;
        for (int i = 0; i < 20 && (reg8(at) & 2); i++) Sleep(1);
    }
}

void push(const u8* data, u32 frames, u32 rate) {
    if (!s_shared) return;
    s_blocks++;
    u32 lead = 0;
    if (s_running) {
        lead = (s_write + kRing - playing()) % kRing;
        const bool stopped = reg8(0x116) & 1;  // (at the end of what there was)
        if (stopped) {
            s_dry++;
            // on from the next descriptor, with silence to get ahead again
            s_running = false;
            reg8(0x116) = 0xFF, reg8(0x176) = 0xFF;
        } else {
            s_leadLow = std::min(s_leadLow, lead), s_leadHigh = std::max(s_leadHigh, lead);
            if (lead > kMost) {
                s_dropped++;
                return;
            }
        }
    }
    if (!s_running && s_blocks > 1 && s_dry) {
        // the controller stands at the end of its last descriptor: fill up from there
        s_write = (s_write + kDescFrames - 1) / kDescFrames * kDescFrames % kRing;
    }
    // the two clocks differ a little: the step follows the distance between writer and player
    if (s_running) s_smoothLead += (s32(lead) - s_smoothLead) / 64;
    const s32 trim = s_running ? std::clamp((s_smoothLead - s32(kAim)) / 4, -400, 400) : 0;  // 1/65536
    const u32 step = u32((u64(rate) << 16) / 48000) * u32(65536 + trim) >> 16;
    const auto put = [&](s32 l, s32 r) {
        s16* o = s_shared->ring[s_write];
        *reinterpret_cast<volatile u32*>(o) = u32(l & 0xFFFF) | (u32(r) << 16);
        s_write = (s_write + 1) % kRing;
    };
    const auto clip = [](s32 v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; };
    if (!s_running)
        for (u32 i = 0; i < kAim - 240; i++) put(0, 0);
    for (u32 i = 0; i < frames; i++, data += 4) {
        memmove(s_last[0], s_last[1], 12);
        s_last[3][0] = s16(data[0] << 8 | data[1]);
        s_last[3][1] = s16(data[2] << 8 | data[3]);
        for (; s_frac < 0x10000; s_frac += step) {
            const s16* c = s_table[s_frac >> 10];
            put(clip((s_last[0][0] * c[0] + s_last[1][0] * c[1] + s_last[2][0] * c[2] + s_last[3][0] * c[3]) >> 14),
                clip((s_last[0][1] * c[0] + s_last[1][1] * c[1] + s_last[2][1] * c[2] + s_last[3][1] * c[3]) >> 14));
        }
        s_frac -= 0x10000;
    }
    __asm__ volatile("sfence");
    filledTo(s_write);
    if (!s_running) {
        s_running = true;
        s_smoothLead = kAim;
        reg8(0x11B) = 0x01;
        reg8(0x17B) = 0x01;
    }
    if (s_blocks % 6000 == 0) {
        logf("audio", "%u blocks: %u to %u ms ahead of the output, ran dry %u times, %u dropped", s_blocks, s_leadLow / 48, s_leadHigh / 48, s_dry, s_dropped);
        s_leadLow = ~0u, s_leadHigh = 0;
    }
}

void setGain(float) {}
void flush() {}

}  // namespace rt::audio
