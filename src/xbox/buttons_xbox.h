// The Xbox controller's buttons in the game's pictures (buttons_xbox.cpp)
#pragma once
#include "../runtime/ctx.h"

namespace rt {
// What to make a texture from: the game's texels, or ours if those are one of its button pictures
const u8* buttonsPicture(u32 fmt, u32 w, u32 h, const u8* src);
}  // namespace rt
