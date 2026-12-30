// The game's GX command stream on the original Xbox. First stage: a null renderer that takes
// the stream (so the GP model, tokens and display copies run as on hardware) and counts frames;
// the NV2A renderer (gx_nv2a.cpp) replaces it.
#include <string>

#include "hw/gx_fifo.h"
#include "platform_xbox.h"
#include "runtime.h"
#include "settings.h"

namespace rt::xbox {
void screenLog(bool on);
}

namespace rt {
double frameRateHz() { return 60000.0 / 1001.0; }
void presentPaced(bool) {}

namespace pacing {
u64 nextRetrace(u64 now, double hz) { return now + u64(double(kTbClock) / hz); }
double frameStep(double real, double) { return real; }
std::string perfText() { return ""; }
}  // namespace pacing

namespace gfx {
namespace {
u64 s_frames = 0;
u64 s_bytes = 0;
void sink(const u8*, u32 len) { s_bytes += len; }
}  // namespace

bool init(int, char**, std::string&, const std::string&) {
    gxSetSink(sink);
    return true;
}
void vblank() { s_frames++; }
u64 frames() { return s_frames; }
std::string stats() { return ""; }
bool menuOpen() { return false; }
float displayAspect() { return settings::get().aspect == settings::Aspect::R16_9 ? 16.f / 9.f : 4.f / 3.f; }
bool launcherShowing() { return false; }
void setHudAnchoring(bool) {}
void noteWidenedAspect(float) {}
void setMenuTiling(bool) {}
GameMouse takeGameMouse() { return {}; }
}  // namespace gfx
}  // namespace rt
