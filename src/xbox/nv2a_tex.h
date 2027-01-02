// Textures for the NV2A renderer (nv2a_tex.cpp): GX textures converted into GPU memory and kept
// there, palettes, and textures the game renders itself (EFB copies).
#pragma once
#include "../runtime/ctx.h"

namespace rt::nv {

struct Tex {
    u32 offset = 0;         // physical address
    u32 format = 0;         // NV097_SET_TEXTURE_FORMAT's value
    u32 pitchReg = 0;       // NV097_SET_TEXTURE_CONTROL1 (linear textures)
    u32 rect = 0;           // NV097_SET_TEXTURE_IMAGE_RECT
    u32 palette = 0;        // NV097_SET_TEXTURE_PALETTE
    u8 levels = 1;
    u8 bytesPerPixel = 0;   // copy targets
    bool linear = false;    // texel coordinates instead of 0..1
    bool scaled = false;    // su / sv are not 1
    u32 hole = 0;           // DXT1: what its transparent texels show on the GameCube, their mean (RGB); 0: it has none
    float su = 1.f, sv = 1.f;  // a GX coordinate of 1 in this texture's units
};

bool texInit(u32 poolBytes);
// The texture for a GX texture map's registers: image0 (size, format), image3 (address), the
// palette register, the number of levels. nullptr if there is none in memory.
const Tex* texGet(u32 image0, u32 image3, u32 tlutReg, u32 levels);
// The palette that is loaded where a palette register points, and texGet as if a certain one was
struct Tlut {
    u32 tmem = ~0u, addr = 0, entries = 0, sum = 0;
};
Tlut texPalette(u32 tlutReg);
const Tex* texGetWith(const Tlut& palette, u32 image0, u32 image3, u32 tlutReg, u32 levels);
bool texStays(const Tex& t);  // it lies in the game's memory and does not make room for others
const Tex* texWhite();  // for a map whose texture is not in memory
void texTlutLoad(u32 tmem, u32 addr, u32 entries);  // BP 0x65
// Whether the CMPR texture at an image3 register's address has a Tex::hole, and how often that changed
bool texHoled(u32 image3);
extern u32 g_texHoleGen;
extern u32 g_texDrops;  // how often a texture has left its place
extern void (*g_texBeforeWait)();  // called before it waits for the GPU to be done with this frame's textures
void texFrameEnd(u32 fence);       // everything used since the last call is behind this mark
void texInvalidate();              // BP 0x66: the game says textures in memory changed

// An EFB copy to addr: the linear target to render it into (w x h, bpp 32 or 16), from row on
const Tex* texCopyTarget(u32 addr, u32 w, u32 h, u32 bpp, bool depth, u32 gxFormat, u32 gxW, u32 gxH, u32& row);

// More memory for them, and back: false if a picture the game rendered is in use there (unless anyway). The GPU must be idle
void texLend(void* memory, u32 phys, u32 bytes);
bool texGiveBack(bool anyway);

struct TexStats {
    u32 used, pool, entries, uploads, uploadBytes, evictions, inPlace, inPlaceBytes;
};
TexStats texStats();

}  // namespace rt::nv
