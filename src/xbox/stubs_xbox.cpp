// The PC port's services that the original Xbox build leaves out (README "PC extras"): online
// co-op, RetroAchievements, Discord, save sync, gyro and mouse aiming, mods and texture packs,
// save states. Each keeps the game on its own path, as the PC build does with them off.
#include <string>

#include "achievements.h"
#include "coop.h"
#include "coop_menu.h"
#include "discord.h"
#include "gyro.h"
#include "mods.h"
#include "pacing.h"
#include "runtime.h"
#include "save_sync.h"
#include "savestate.h"

namespace rt {

u64 g_idleTb = 0;

namespace coop {
void frame(Ctx&, bool) {}
bool isPartner(u32) { return false; }
bool session() { return false; }
bool replaying() { return false; }
void missionStart() {}
bool lifeLost() { return false; }
bool skipWanted(u32) { return false; }
void skipped(u32) {}
void boltFired(Ctx&) {}
void torpedoFired(Ctx&) {}
bool areaTriggers(Ctx&, void (*)(Ctx&)) { return false; }
}  // namespace coop
namespace coopmenu {
void afterLoad() {}
}  // namespace coopmenu
namespace ra {
void frame() {}
}  // namespace ra
namespace discord {
void gameFrame(Phase) {}
void setLevel(int) {}
const char* missionName(int) { return ""; }
}  // namespace discord
namespace gyro {
void setFlight(bool) {}
bool crosshair(float&, float&) { return false; }
}  // namespace gyro
namespace savesync {
void cardWriteBegin() {}
void cardWriteEnd() {}
}  // namespace savesync
namespace mods {
bool dataDirGiven() { return false; }
bool portable() { return true; }
std::string userDir();  // platform_xbox.cpp
}  // namespace mods
namespace state {
volatile bool g_pending = false;
void service(Ctx&) {}
}  // namespace state

}  // namespace rt

// The co-op build's hooks (coop.cpp, coop_menu.cpp): the game's own functions, as with no session
namespace rt {
void hle_CraftShutdown(Ctx& c) { ORIG(CraftShutdown)(c); }
void hle_PlayerCreate(Ctx& c) { ORIG(PlayerCreate)(c); }
void hle_CraftManagerClose(Ctx& c) { ORIG(CraftManagerClose)(c); }
void hle_CraftSetup(Ctx& c) { ORIG(CraftSetup)(c); }
void hle_CraftDraw(Ctx& c) { ORIG(CraftDraw)(c); }
void hle_CraftAtEdge(Ctx& c) { ORIG(CraftAtEdge)(c); }
void hle_HudCraftSymbols(Ctx& c) { ORIG(HudCraftSymbols)(c); }
void hle_HudCraftSymbolsDrop(Ctx& c) { ORIG(HudCraftSymbolsDrop)(c); }
void hle_LevelObjectSpawn(Ctx& c) { ORIG(LevelObjectSpawn)(c); }
void hle_HitObject(Ctx& c) { ORIG(HitObject)(c); }
void hle_HitObjectId(Ctx& c) { ORIG(HitObjectId)(c); }
void hle_StatsObjectDestroyed(Ctx& c) { ORIG(StatsObjectDestroyed)(c); }
void hle_MuzzleFlash(Ctx& c) { ORIG(MuzzleFlash)(c); }
void hle_MissionLoop(Ctx& c) { ORIG(MissionLoop)(c); }
void hle_StatsTick(Ctx& c) { ORIG(StatsTick)(c); }
void hle_TitleSetup(Ctx& c) { ORIG(TitleSetup)(c); }
void hle_TitleInput(Ctx& c) { ORIG(TitleInput)(c); }
void hle_OptionsSetup(Ctx& c) { ORIG(OptionsSetup)(c); }
void hle_OptionsInput(Ctx& c) { ORIG(OptionsInput)(c); }
}  // namespace rt
