// Vertex programs for the GX transform unit (nv2a_vp.cpp): an assembler for the NV2A's vertex
// instructions and the generator that turns a GX vertex setup into a program.
#pragma once
#include "../runtime/ctx.h"

namespace rt::nv {

// Constant registers (as the push buffer counts them, 0..191)
enum : u32 {
    kCMtx = 0,       // XF position / texture matrix rows 0..63
    kCNrm = 64,      // XF normal matrix rows 0..31
    kCLight = 96,    // 8 lights x 5: position, direction, color, A (angle), K (distance)
    kCProj = 136,    // projection and the viewport's scale: 4 rows
    kCMisc = 140,    // x: position scale, y: position matrix row, z: 1, w: normal scale
    kCOne = 141,     // 0, 1, 0.5, -1
    kCTexIn = 142,   // the 4 texture coordinate sets' scales
    kCFog = 143,     // x: fog depth a unit of w, y: offset
    kCUnit = 144,    // 4 units: x, y: scale of the result, z: matrix row
    kCPost = 148,    // 4 units x 3 rows: post-transform matrices
    kCMat = 160,     // material colors 0, 1
    kCAmb = 162,     // ambient colors 0, 1
    kCShadow = 164,  // 4 units: x: the matrix row of the depth to compare with, y: its scale
    kCScreen = 176,  // the viewport's origin, added after the division: far away a rounding step of a depth
                     // times w is several depth steps, and the game's far clouds are tested against each other
    kCShadowPost = 168,  // 4 units x 2: rows 0 and 2 of that coordinate's post-transform matrix
};

// What a program depends on. Compared bytewise: clear it before filling.
constexpr u8 kVpFar = 31;  // VpKey::depth[].src: always the same, near the far end

struct VpKey {
    u8 posShort;   // position as shorts, the matrix index in w
    u8 mtxIdx;     // a matrix index per vertex
    u8 normal;     // a normal
    u8 colors;     // bit 0, 1: color 0, 1 per vertex
    u8 numChans;
    u8 unread;     // a bit a color nobody reads
    u8 numUnits;   // texture units
    u8 fog;
    u8 texMtxIdx;  // bit u: unit u's matrix row comes per vertex (v15)
    u16 chan[4];   // color 0, color 1, alpha 0, alpha 1: XF 0x100E..0x1011
    u8 lightFlags[8];  // bit 0: no angle attenuation, bit 1: no distance attenuation
    struct Unit {
        u8 type;      // 0 matrix, 2 color 0, 3 color 1, 4 pass through (identity)
        u8 src;       // XF source row
        u8 in;        // the coordinate set (0..3) for a texture source
        u8 proj;      // three rows
        u8 post;      // a post-transform matrix
        u8 scaled;    // the result is scaled
        u8 abc1;      // the source's third component is its own
        u8 pad;
    } unit[4], depth[4];  // depth: for a shadow map, where the third component comes from
    u8 shadow;         // a bit a unit
};

struct VpProgram {
    VpKey key;
    u16 length = 0;       // instructions
    s16 at = -1;          // where it is in the GPU's program memory, -1: not
    u32 code[136 * 4];
    u32 serial = 0;       // never the same for two
    bool used = true;     // lately
};

void vpGenerate(VpProgram& p);  // code from key
int vpCopyProgram(u32* code);   // v0 -> position, v9 -> texture coordinate 0; returns instructions

}  // namespace rt::nv
