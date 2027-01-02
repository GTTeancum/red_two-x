// Functions of the game replaced on the original Xbox only (config/xbox/hooks.txt).
#include "runtime.h"
#include "settings.h"
#include "table.h"
#include "platform_xbox.h"

namespace rt {

// The boot screen's level: the LucasArts intro and the logos. Test builds with the setting go
// straight on to the front end (the PC port plays the scene at full speed, unseen).
void hle_BootIntro(Ctx& c) {
    if (settings::get().skipLogos) {
        logf("skip", "the intro and the logos left out");
        return;
    }
    ORIG(BootIntro)(c);
}

// The menus. A test build can go straight to a mission: its number in D:\\skip.txt.
void hle_FrontEnd(Ctx& c) {
    if (xbox::g_testMission >= 0) {
        logf("skip", "straight to mission %d", xbox::g_testMission);
        wr32(0x7FDE8258, u32(xbox::g_testMission));
        wr32(0x7FDE825C, 0);
        wr32(0x7FDE8254, 3);
        xbox::g_testMission = -1;
        return;
    }
    ORIG(FrontEnd)(c);
}

// The loop of a mission's frames. Measuring (platform_xbox.h g_benchFrames) starts with the same random numbers.
void hle_MissionLoop(Ctx& c) {
    if (xbox::g_benchFrames) {
        xbox::g_benchFrame = 0;
        wr32(0x80095E18, 12345), wr32(0x80095C60, 1);
        wr32(0x7FDE8288, d2s(1.0 / 29.97));
        logf("bench", "the mission starts");
    }
    ORIG(MissionLoop)(c);
}
// (the cache model's plugin starts and ends here)
extern "C" [[gnu::noinline]] void r2_benchMark() { __asm__ volatile("nop"); }
namespace xbox {
bool benchStep() {
    if (!g_benchFrames || g_benchFrame < 0) return false;
    const int n = ++g_benchFrame;
    if (n == g_benchFrom || n == g_benchFrom + g_benchFrames) {
        const u32 craft = rd32(0x7FDEFE14);
        logf("bench", "frame %d: at %.3f %.3f %.3f", n, double(bflt(rd32(craft + 0xA8))), double(bflt(rd32(craft + 0xAC))), double(bflt(rd32(craft + 0xB0))));
        r2_benchMark();
        if (n != g_benchFrom && g_benchHold)
            logf("bench", "hold"), sleepForever();
    }
    return true;
}
}  // namespace xbox
}  // namespace rt
