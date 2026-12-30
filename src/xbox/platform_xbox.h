// The original Xbox build's platform layer (src/xbox): video modes, the log, paths.
#pragma once
#include <string>

namespace rt::xbox {
extern bool g_traceFrame;  // log the next frame's draws (gfx_xbox.cpp)
extern int g_testMission;  // the mission a test build starts with (hle_xbox.cpp), -1: none

struct Video {
    int width = 640, height = 480;  // the mode set (640x480 for 480i and 480p, 1280x720 for 720p)
    bool widescreen = false;        // the dashboard's 16:9 setting
    bool progressive = false;       // 480p or 720p
    bool hd720 = false;             // 720p
    bool pal = false;               // a PAL console's 50 Hz picture (the game asks for 60)
};
const Video& video();  // read from the dashboard's settings (once)
void videoInit();      // sets the mode

void serialInit();                            // the debug log over XEMU's serial port (R2_XBOX_SERIAL builds)
void logWrite(const char* text, size_t len);  // serial, screen while booting, and the log file
std::string dataDir();                        // where the program sits (D:\), for the disc image
std::string saveDir();                        // the memory card's folder on the hard disk (E:\UDATA\...)

}  // namespace rt::xbox
