// Meshes straight to the renderer (mesh_xbox.cpp, gfx_xbox.cpp), as the commands they stand for would do
#pragma once
#include "runtime.h"
#include "simd_xbox.h"

namespace rt::gfx {

struct MeshArrays {
    u32 addr[4], stride[4];  // positions, normals, colors, texture coordinates; 0: none
};
void meshArrays(const MeshArrays& a);
void meshRows(u32 at, const float* from, u32 n);              // whole rows to where matrices lie, in this processor's order
void meshNormals(u32 row, const float* from, float scale);    // nine numbers
void meshList(u32 addr, u32 size);                        // a display list

// What a material came to, kept (gfx_xbox.cpp, looks): key stands for the material and all the game looks at when it sets it
// up; lookAmbient adds what the chip's registers have to do with it. What is pending has gone to the renderer. wanted: the
// pictures that material asked the game to make for the next frame (RenderState::mWanted).
u64 lookAmbient(u64 key, u32 format, u32 lights);
// shine: the turn of the matrix of highlights (coordinates' matrices 64 and 73 here), and how large these two are now
struct Shine {
    float turn[9], scale, texel;
};
bool lookStart(u64 key, float& scale, u32& wanted, u32 color, const Shine& shine, u32 shadow, u32 alpha1 = 256);  // true: meshes are drawn with it, until lookEnd
void lookEnd();
void lookMake(u64 key, float scale, u32 wanted, u32 color, u32 list, u32 alpha1 = 256);  // (of its first mesh) after the game has set it up

void konst(u32 number, u32 rgba);                         // a color constant of the combiners

// How far the finer models of the ground reach, as a part of what the game asks for (gfx_xbox.cpp chooseDetail)
float detail();

}  // namespace rt::gfx

namespace rt {

// The same model (made of one piece, without bones) at many places: what its material sets is set once. All of them have a color
// other than white, or none, and are see-through, or none
struct StaticPlace {
    simd::Mtx place;  // as the camera sees it
    u32 color;
};
void staticModelsDraw(Ctx& c, u32 model, const StaticPlace* const* places, u32 count);

}  // namespace rt
