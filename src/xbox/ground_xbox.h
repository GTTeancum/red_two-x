// The heightmap terrain on its own way to the graphics chip (height_xbox.cpp makes it, gfx_xbox.cpp draws it):
// the chip reads the vertices from memory, the pieces go out as numbers of vertices.
#pragma once
#include "runtime.h"

namespace rt::gfx {

struct GroundVertex {
    u32 xy;      // x, height
    u32 z;       // z; bits 24.. shade (the second color's alpha)
    u32 normal;  // 11, 11, 10 bits
    u32 color;   // alpha, shade three times
};
struct GroundPiece {  // a square of the map: rows of strips
    u32 image;        // the texture that is its own (BP 0x94), groundDraw with a matrix
    u32 offset, format;  // (groundDraw's: where that is, and what)
    u16 first, stride;
    s16 column, row;
    u16 squares;      // to a side
};

// The game's vertex buffers (three of 11 bytes a vertex at a guest address): two of ours lie there instead
void groundRoom(u32 guest, u32 vertices);
// The buffer to fill now, for what the game takes for its buffer at a guest address; null: there is none
GroundVertex* groundStart(u32 guest);
bool groundReady();  // whether this frame's vertices are in one
// Draws pieces that differ in nothing but their vertices and, with a matrix (its number, or -1), their own
// texture and where it lies. false: nothing is drawn.
bool groundDraw(GroundPiece* piece, u32 count, int matrix);

}  // namespace rt::gfx
