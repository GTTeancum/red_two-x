// The Xbox GPU (NV2A) below the renderer: setup through nxdk's pbkit, a push buffer that is a
// ring (the CPU writes while the GPU reads, no wait at the frame's end), fences, and page flips
// the GPU waits for itself (nv2a_kit.c).
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct R2GpuConfig {
    int width, height;      // the render target
    int bytesPerPixel;      // 4 (A8R8G8B8) or 2 (R5G6B5)
    int buffers;            // 2 or 3 page-flipped color buffers
    uint32_t pushBytes;     // the push buffer's size
} R2GpuConfig;

extern R2GpuConfig r2gpu_cfg;
extern uint32_t r2gpu_colorPitch, r2gpu_zetaPitch;

int r2gpu_init(const R2GpuConfig* cfg);  // 0: ready (the video mode is set already)

// Push buffer: r2gpu_reserve(n) returns where to write up to n dwords (contiguous); r2gpu_commit
// says where writing stopped. The GPU gets what is committed at the next kick (commit kicks by
// itself every few KiB).
uint32_t* r2gpu_reserve(uint32_t dwords);
void r2gpu_commit(uint32_t* end);
void r2gpu_kick(void);

uint32_t r2gpu_fence(void);          // a mark behind everything sent so far
int r2gpu_passed(uint32_t fence);    // the GPU has drawn everything before the mark
void r2gpu_wait(uint32_t fence);

uint32_t r2gpu_backBuffer(void);     // physical address of the color buffer being drawn
uint32_t r2gpu_zetaBuffer(void);
void* r2gpu_backBufferPtr(void);
void r2gpu_flip(void);               // the back buffer is complete: shown at the next vertical blank

extern volatile uint32_t r2gpu_vblanks;     // vertical blanks since the start
extern volatile uint64_t r2gpu_vblankTsc;   // the time stamp counter at the last one
extern volatile uint32_t r2gpu_drawTsc;     // cycles the GPU took from the start to the end of the last frame it finished
extern volatile uint32_t r2gpu_drawnShown;  // frames the GPU started in the buffer on the screen (none, if it waits as it should)
extern uint32_t r2gpu_nudges;               // times it had to be told of a flip a second time (none, too)
extern uint32_t r2gpu_pixels, r2gpu_pixelFrames;  // pixels drawn in the frames that had them counted (one in eight)
extern volatile uint32_t r2gpu_samples, r2gpu_busySamples;  // times a timer looked at the GPU (1 kHz), and found it working
typedef struct {
    uint32_t source, cls, method, data;
} R2GpuError;
extern volatile uint32_t r2gpu_errorCount;  // commands the GPU refused (they are skipped)
extern R2GpuError r2gpu_errors[16];         // the last of them, by count & 15
void r2gpu_state(char* text, int size);     // for the log
extern uint64_t r2gpu_waitTsc;              // time the CPU has waited for the GPU

#define R2_M(method, count) (((uint32_t)(count) << 18) | (uint32_t)(method))
#define R2_MN(method, count) (0x40000000u | ((uint32_t)(count) << 18) | (uint32_t)(method))  // same method for every dword

#ifdef __cplusplus
}
#endif
