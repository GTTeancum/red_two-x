// Functions of the game replaced on the original Xbox only (config/xbox/hooks.txt).
#include "runtime.h"
#include "settings.h"
#include "table.h"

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

}  // namespace rt
