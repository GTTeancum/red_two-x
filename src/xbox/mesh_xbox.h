// Meshes straight to the renderer (mesh_xbox.cpp, gfx_xbox.cpp), as the commands they stand for would do
#pragma once
#include "runtime.h"

namespace rt::gfx {

struct MeshArrays {
    u32 addr[4], stride[4];  // positions, normals, colors, texture coordinates; 0: none
};
void meshArrays(const MeshArrays& a);
void meshRows(u32 at, const float* from, u32 n);              // whole rows to where matrices lie, in this processor's order
void meshNormals(u32 row, const float* from, float scale);    // nine numbers
void meshList(u32 addr, u32 size);                        // a display list

// How far the finer models of the ground reach, as a part of what the game asks for (gfx_xbox.cpp chooseDetail)
float detail();

}  // namespace rt::gfx
