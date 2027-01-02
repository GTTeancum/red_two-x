// Settings on the original Xbox: no settings file or menu. The picture follows the dashboard's
// video settings (widescreen, 480p, 720p: platform_xbox.cpp xboxVideo), the rest is the PC
// port's defaults with its PC-only features off.
#include "settings.h"

#include <cstdio>
#include <cstdlib>

#include "platform_xbox.h"

namespace rt::xbox {
int g_testMission = -1;
int g_benchFrom = 0, g_benchFrames = 0, g_benchFrame = -1, g_benchHold = 0;
}

namespace rt::settings {

Settings& get() {
    static Settings s = [] {
        Settings d;
        d.launcher = false;
        d.checkUpdates = false;
        d.discordPresence = false;
        d.achievements = false;
        d.customTextures = false;
        d.prefetchTextures = false;
        d.precompileShaders = false;
        d.ubershaders = false;
        d.backgroundAudio = true;
        d.fps = 60;
        d.aspect = xbox::video().widescreen ? Aspect::R16_9 : Aspect::R4_3;
        d.hudEdges = true;
        d.tileMenus = true;
        d.buttonPrompts = ButtonPrompts::Xbox;
        d.gyroMode = GyroMode::Off;
        d.mouseAim = MouseAim::Off;
#ifdef R2_XBOX_SERIAL
        if (FILE* f = fopen("D:\\skip.txt", "rb")) {  // test builds: straight to the menus
            d.skipLogos = d.skipCutscenes = true;
            char text[16] = {};
            if (fread(text, 1, sizeof text - 1, f) && text[0] >= '0' && text[0] <= '9') xbox::g_testMission = atoi(text);
            if (text[0] == 'n') d.skipLogos = d.skipCutscenes = false;  // (no: everything from the start)
            fclose(f);
        }
        if (FILE* f = fopen("D:\\bench.txt", "rb")) {
            char text[32] = {};
            if (fread(text, 1, sizeof text - 1, f)) sscanf(text, "%d %d %d", &xbox::g_benchFrom, &xbox::g_benchFrames, &xbox::g_benchHold);
            fclose(f);
        }
#endif
        return d;
    }();
    return s;
}
void load() {}
bool save() { return false; }

const char* gameLanguageName(GameLanguage l) {
    switch (l) {
    case GameLanguage::English: return "english";
    case GameLanguage::British: return "british";
    case GameLanguage::French: return "french";
    case GameLanguage::German: return "german";
    case GameLanguage::Italian: return "italian";
    case GameLanguage::Spanish: return "spanish";
    case GameLanguage::Japanese: return "japanese";
    default: return "disc";
    }
}

}  // namespace rt::settings
