// The original Xbox build's platform layer (src/xbox): video modes, the log, paths.
#pragma once
#include <string>

#include "../runtime/ctx.h"

namespace rt::xbox {
extern bool g_traceFrame;  // log the next frame's draws (gfx_xbox.cpp)
// Test builds: a mission flown the same way each time, for measuring (settings_xbox.cpp; D:\bench.txt: "<first frame> <frames>")
extern int g_benchFrom, g_benchFrames, g_benchFrame, g_benchHold;  // (g_benchFrame: -1 until the mission's loop starts; hold: the last picture stays)
[[noreturn]] void sleepForever();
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
// The log (diag_xbox.cpp)
void logOpen();                               // D:\red_two.log (the first thing the program does)
void logTell();                               // where the log is, or why there is none
void logWatch(bool game);                     // starts the watching thread; then (game): the game thread starts
void logWrite(const char* text, size_t len);  // serial, screen while booting, and the log file
void logAtOnce(bool on);                      // each line on the disk before the program goes on (while booting)
void logFlush();
void screenLog(bool on);                      // (until the renderer takes the picture)
bool screenLogs();
constexpr int kScreenRows = 26;
void screenText(int row, const char* text, u32 color = 0xFFFFFFFF);  // onto the picture being shown, from anywhere (screen_xbox.cpp)
void stopped(const char* why, const char* where);  // a fatal error: on the screen before anything that may wait
void step(const char* what, u32 value = 0);   // what the program is about to do: a line in the log while booting, told if it gets stuck (what: a constant)
void at(const char* what, u32 value = 0);     // the same for things done many times a frame: only the last is kept
// The processor's own counters (a real one's: XEMU has none), the waits left out
void perfIdle(bool over);                     // the game thread starts or ends a wait
void perfReport(u32 frames, u32 workUs);      // to the log, for the frames since the last report
u32 leastFreeKiB();                          // of memory, since the start
std::string dataDir();                        // where the program sits (D:\), for the disc image
std::string saveDir();                        // the memory card's folder: E:\UDATA\<title ID>\, or D:\ if there is no writing there

}  // namespace rt::xbox
