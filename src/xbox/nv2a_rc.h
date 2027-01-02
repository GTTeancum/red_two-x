// The GX texture environment (TEV) as NV2A register combiners (nv2a_rc.cpp).
#pragma once
#include "../runtime/ctx.h"

namespace rt::nv {

// The TEV registers a setup depends on. Compared bytewise: clear it before filling.
constexpr u8 kFarShadow = 9;

struct RcKey {
    u8 stages;       // 1..16
    u8 fog;
    u8 intensity;    // a bit a texture map: I4 or I8, its alpha is its blue
    u8 depthMaps;    // a bit a texture map: a copy of depth (a shadow map)
    u8 holes;        // a bit a texture map: DXT1 with transparent texels, black on the NV2A, not on the GameCube
    u8 negative;     // a bit a TEV register whose color has a component below 0, << 4: its alpha
    u32 color[16], alpha[16];  // BP 0xC0.., 0xC1..
    u16 order[16];   // the stage's half of BP 0x28..: map, coordinate, enable, raster color
    u16 konst[16];   // color selector | alpha selector << 5
    u8 swap[4][4];   // the swap tables' channels
    u16 part;        // 0: all of it; else what this pass of several draws (Part)
};

// What does not fit (the ground, with up to seven textures) is drawn more than once, where the setup
// ends the way the game's landscapes do: PREV = surface * light, and perhaps a fog from a texture
// over it. Later passes multiply what is there, or blend over it. Any setup with such a fog can have
// that in a pass of its own, and GX's own fog comes after everything.
enum Part : u16 { kSurface = 1, kLight = 2, kHaze = 4, kDetail = 8, kMist = 16, kBase = 32, kGlow = 64, kMask = 128, kPaint = 192, kCut = 256, kUnder = 512, kOver = 1024 };  // kDetail: the surface's last factor goes with the light; kMist: GX's fog
// (kMask: only the alpha, kPaint: only the color; what is blended by its alpha is drawn so: first the
// alpha into the back buffer's, which the game does not use, then the color by that)
// (kUnder and kOver: PREV where the register's alpha is 0, else the register, blended by its alpha: the
// screen of the Millennium Falcon's guns; one is blended after the other)
// (kCut, with a first pass: the alpha is right too, for the alpha test)
// (kBase and kGlow: PREV = PREV + x * y, the highlights of the craft, is drawn as the one, then the other added)

// Where a combiner stage's constant comes from
enum : u8 {
    kFacNone = 0,
    kFacReg = 1,     // + 0..3: TEV register PREV, C0, C1, C2 (its color, or its alpha)
    kFacKonst = 8,   // + the selector (5 bits)
    kFacSigned = 40, // + 0..3: a TEV register as (value + 1) / 2, read back with the expanding map
    kFacHole = 44,   // + 0..3: a unit's color for its texture's transparent texels (Tex::hole)
};

struct RcProgram {
    RcKey key;
    u32 serial = 0;  // never the same for two
    bool used = true;  // lately
    u8 count;        // combiner stages
    u8 units;        // textures
    bool ras1;       // uses color channel 1
    u8 reads;        // a bit a color channel the combiners read
    bool approximate;
    struct {
        u8 map, coord;
        u8 shadow;   // 1 + the coordinate whose s is the depth to compare with; 0: a plain texture; kFarShadow: with the far end
    } unit[4];
    u32 colorIn[8], colorOut[8], alphaIn[8], alphaOut[8];
    struct {
        u8 rgb, a;
    } fac[8][2];
    u32 final0, final1;
    u8 passes;       // of a setup that does not fit: how many draw it (0: it can't be taken apart)
    u16 parts[4];    // what each does
    bool masks;      // it can be blended by its alpha: fits as kMask, then those
    bool stacks;     // fits as kUnder and kOver
    bool cuts;       // the first of them fits with kCut
    bool fog;        // reads the fog
    u8 holes;        // RcKey's, unless there is no room for it
};

void rcGenerate(RcProgram& p);

}  // namespace rt::nv
