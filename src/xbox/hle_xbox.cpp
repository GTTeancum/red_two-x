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

}  // namespace rt
