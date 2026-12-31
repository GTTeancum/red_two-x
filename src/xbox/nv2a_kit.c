// See nv2a_kit.h. nxdk's pbkit.c is compiled into this file, so its setup of the GPU (channels,
// graphics context, tiles, interrupts) is used as it is while the parts a full game needs
// otherwise are replaced: its three 32-bit buffers of the video mode's size, a push buffer that
// is waited for each frame, and render target changes through interrupts.
#include <assert.h>
#include <hal/video.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#include "nv2a_kit.h"

R2GpuConfig r2gpu_cfg;
uint32_t r2gpu_colorPitch, r2gpu_zetaPitch;
volatile uint32_t r2gpu_vblanks;
volatile uint64_t r2gpu_vblankTsc;
uint64_t r2gpu_waitTsc;

static inline uint64_t tsc(void) {
    uint64_t v;
    __asm__ volatile("rdtsc" : "=A"(v));
    return v;
}

// pbkit's vertical blank handler pulses its event last: a hook to note the time
static NTSTATUS vblankPulse(HANDLE event, PLONG was) {
    r2gpu_vblankTsc = tsc();
    r2gpu_vblanks++;
    return NtPulseEvent(event, was);
}

// pbkit allocates the color buffers (three) and then the depth buffer with 16 KiB alignment
static int s_bigAllocs;
static PVOID kitAlloc(SIZE_T size, PHYSICAL_ADDRESS low, PHYSICAL_ADDRESS high, ULONG align, ULONG protect) {
    // the few words the GPU writes for the processor (s_mark): it does not tell the cache
    if (size <= 32) return MmAllocateContiguousMemoryEx(0x1000, low, high, 0, PAGE_READWRITE | PAGE_NOCACHE);
    if (align == 0x4000 && s_bigAllocs++ == 0) size = size / 3 * r2gpu_cfg.buffers;
    size = (size + 0x3FFF) & ~(SIZE_T)0x3FFF;
    return MmAllocateContiguousMemoryEx(size, low, high, align, protect);
}
static VIDEO_MODE kitVideoMode(void) {
    VIDEO_MODE vm = XVideoGetMode();
    vm.width = r2gpu_cfg.width;
    vm.height = r2gpu_cfg.height;
    vm.bpp = r2gpu_cfg.bytesPerPixel * 8;
    return vm;
}

volatile uint32_t r2gpu_drawTsc, r2gpu_samples, r2gpu_busySamples, r2gpu_errorCount;
R2GpuError r2gpu_errors[16];
static uint64_t s_drawStart;
static volatile int s_drawing;
#define MARK_START 0x7252  // the GPU starts a frame (NV097_NO_OPERATION's data; pbkit's own are small)

static VOID __stdcall kitDpc(PKDPC dpc, PVOID ctx, PVOID a, PVOID b);

static int refused(void);
static void kitShow(void) {}
#define KeInitializeDpc(dpc, routine, ctx) (KeInitializeDpc)(dpc, kitDpc, ctx)

// pbkit's messages. Most come from its interrupt routine, where nothing may wait (the log can): they
// are kept for the next frame's end. A MARK_START that arrives while that routine is busy with
// something else is one of them: it does not know the mark.
extern void r2gpu_print(const char* fmt, ...);
static char s_message[200];
static volatile int s_hasMessage;
static void kitMessage(const char* fmt, ...) {
    va_list ap;
    if (!strncmp(fmt, "Unknown subProgID", 17)) {
        va_start(ap, fmt);
        const DWORD id = va_arg(ap, DWORD);
        va_end(ap);
        if (id == MARK_START) {
            s_drawStart = tsc();
            s_drawing = 1;
            return;
        }
    }
    if (s_hasMessage) return;
    va_start(ap, fmt);
    vsnprintf(s_message, sizeof s_message, fmt, ap);
    va_end(ap);
    s_hasMessage = 1;
}
#define MmAllocateContiguousMemoryEx kitAlloc
#define XVideoGetMode kitVideoMode
#define NtPulseEvent vblankPulse
#define debugPrint kitMessage  // (its errors: the screen is ours)
// At a refused command pbkit's interrupt routine puts nxdk's frame buffer on the screen (it is gone by
// then) and waits for ever. kitDpc takes the first of them, but others come while pbkit's loop runs.
// Its one Sleep, in that endless loop, leaves the loop, and its call to show that screen (no argument;
// the definition has "void") does nothing.
#define Sleep(ms) if (refused()) break
#define pb_show_debug_screen(...) kitShow##__VA_ARGS__(__VA_ARGS__)
#include <pbkit/pbkit.c>
#undef MmAllocateContiguousMemoryEx
#undef XVideoGetMode
#undef NtPulseEvent
#undef debugPrint
#undef Sleep
#undef pb_show_debug_screen
#undef KeInitializeDpc

static uint32_t *s_head, *s_end;  // the ring; s_end leaves room for the jump back
static uint32_t* s_w;             // where the next command goes
static uint32_t* s_kicked;        // what the GPU has been told of
static uint32_t* s_limit;         // up to here (exclusive) nothing unread is overwritten
static int s_back = 1;            // index of the buffer being drawn
static uint32_t s_fence;          // the last mark sent
static volatile uint32_t* s_mark; // the GPU writes the marks here

// A command the GPU has refused (XEMU never refuses one): noted for the log, and left out.
static int refused(void) {
    R2GpuError* e = &r2gpu_errors[r2gpu_errorCount & 15];
    e->source = VIDEOREG(NV_PGRAPH_NSOURCE);
    e->cls = VIDEOREG(NV_PGRAPH_CTX_SWITCH1) & NV_PGRAPH_CTX_SWITCH1_GRCLASS;
    e->method = VIDEOREG(NV_PGRAPH_TRAPPED_ADDR) & NV_PGRAPH_TRAPPED_ADDR_MTHD;
    e->data = VIDEOREG(NV_PGRAPH_TRAPPED_DATA_LOW);
    r2gpu_errorCount++;
    VIDEOREG(NV_PGRAPH_INTR) = NV_PGRAPH_INTR_NOTIFY_RESET | NV_PGRAPH_INTR_ERROR_RESET;
    VIDEOREG(NV_PGRAPH_FIFO) = NV_PGRAPH_FIFO_ACCESS_ENABLE;
    return 1;
}

// pbkit's interrupt routine halts the console at the first command the GPU refuses; and it has no
// use for the marks a frame starts and ends with. Both are taken here before it runs.
static VOID __stdcall kitDpc(PKDPC dpc, PVOID ctx, PVOID a, PVOID b) {
    if (VIDEOREG(NV_PMC_INTR_0) & NV_PMC_INTR_0_PGRAPH_PENDING) {
        const DWORD status = VIDEOREG(NV_PGRAPH_INTR), source = VIDEOREG(NV_PGRAPH_NSOURCE);
        if ((status & (NV_PGRAPH_INTR_NOTIFY_PENDING | NV_PGRAPH_INTR_ERROR_PENDING)) && source) {
            const DWORD method = VIDEOREG(NV_PGRAPH_TRAPPED_ADDR) & NV_PGRAPH_TRAPPED_ADDR_MTHD, data = VIDEOREG(NV_PGRAPH_TRAPPED_DATA_LOW);
            if (method == 0x100 && !(source & NV_PGRAPH_NSOURCE_ILLEGAL_MTHD_PENDING)) {
                if (data == PB_FINISHED) {
                    r2gpu_drawTsc = (uint32_t)(tsc() - s_drawStart);
                    s_drawing = 0;
                } else if (data == MARK_START) {
                    s_drawStart = tsc();
                    s_drawing = 1;
                    VIDEOREG(NV_PGRAPH_INTR) = NV_PGRAPH_INTR_ERROR_RESET;
                    VIDEOREG(NV_PGRAPH_FIFO) = NV_PGRAPH_FIFO_ACCESS_ENABLE;
                }
            } else {
                refused();
            }
        }
    }
    DPC(dpc, ctx, a, b);
}

static KTIMER s_sampleTimer;
static KDPC s_sampleDpc;
static VOID __stdcall sample(PKDPC dpc, PVOID ctx, PVOID a, PVOID b) {
    r2gpu_samples++;
    if (s_drawing && VIDEOREG(NV_PGRAPH_STATUS)) r2gpu_busySamples++;
}

void r2gpu_state(char* text, int size) {
    if (!s_mark || !pb_DmaUserAddr) {
        snprintf(text, size, "not started");
        return;
    }
    snprintf(text, size, "marks %X of %X, reads at %08X, told to go to %08X (ring from %08X), graphics %08X, interrupts %08X source %08X, fifo %08X, %u errors, drawing %d",
             (unsigned)*s_mark, (unsigned)s_fence, (unsigned)*(pb_DmaUserAddr + 0x44 / 4), (unsigned)*(pb_DmaUserAddr + 0x40 / 4), (unsigned)s_head & 0x03FFFFFF,
             (unsigned)VIDEOREG(NV_PGRAPH_STATUS), (unsigned)VIDEOREG(NV_PGRAPH_INTR), (unsigned)VIDEOREG(NV_PGRAPH_NSOURCE), (unsigned)VIDEOREG(NV_PFIFO_INTR_0),
             (unsigned)r2gpu_errorCount, s_drawing);
}

// Where the GPU reads; inside a called list (gfx_xbox.cpp) it says nothing about the ring: 0
static inline uint32_t* gpuGet(void) {
    uint32_t* g = (uint32_t*)((*(pb_DmaUserAddr + 0x44 / 4)) | 0x80000000u);
    return g >= s_head && g <= s_end + 8 ? g : 0;
}

void r2gpu_kick(void) {
    if (s_w == s_kicked) return;
    pb_Put = s_w;
    pb_start();
    s_kicked = s_w;
}

// Waits until n dwords can be written: at s_w, or at the head (wrap) with the jump going to s_w.
// What the GPU has not read yet is [get, s_w), around the ring's end if get > s_w.
static void waitFor(uint32_t n, int wrap) {
    uint64_t t0 = 0;
    for (;;) {
        uint32_t* g = gpuGet();
        if (!g) {
            if (!t0) r2gpu_kick(), t0 = tsc();
            continue;
        }
        if (!wrap && g <= s_w) {
            s_limit = s_end;
            break;
        }
        if (wrap ? g <= s_w && g > s_head + n : g > s_w + n) {
            s_limit = g - 1;
            break;
        }
        if (!t0) {
            r2gpu_kick();
            t0 = tsc();
        }
    }
    if (t0) r2gpu_waitTsc += tsc() - t0;
}

// (n: at most half the ring)
uint32_t* r2gpu_reserve(uint32_t n) {
    if (s_w + n < s_limit) return s_w;
    if (s_w + n >= s_end) {
        waitFor(n, 1);
        *s_w = ((uint32_t)s_head & 0x0FFFFFFF) | 1;  // jump to the head
        pb_Put = s_w = s_head;
        pb_start();
        s_kicked = s_w;
        return s_w;
    }
    waitFor(n, 0);
    return s_w;
}

void r2gpu_commit(uint32_t* end) {
    s_w = end;
    if (s_w - s_kicked > 2048 || s_w < s_kicked) r2gpu_kick();
}

uint32_t r2gpu_fence(void) {
    uint32_t* p = r2gpu_reserve(4);
    *p++ = R2_M(NV097_SET_SEMAPHORE_OFFSET, 1);
    *p++ = 0;
    *p++ = R2_M(NV097_BACK_END_WRITE_SEMAPHORE_RELEASE, 1);
    *p++ = ++s_fence;
    r2gpu_commit(p);
    return s_fence;
}
int r2gpu_passed(uint32_t fence) { return (int32_t)(*s_mark - fence) >= 0; }
void r2gpu_wait(uint32_t fence) {
    if (r2gpu_passed(fence)) return;
    r2gpu_kick();
    uint64_t t0 = tsc();
    while (!r2gpu_passed(fence)) __asm__ volatile("pause");
    r2gpu_waitTsc += tsc() - t0;
}

uint32_t r2gpu_backBuffer(void) { return pb_FBAddr[s_back] & 0x03FFFFFF; }
void* r2gpu_backBufferPtr(void) { return (void*)pb_FBAddr[s_back]; }
uint32_t r2gpu_zetaBuffer(void) { return pb_DSAddr & 0x03FFFFFF; }

void r2gpu_flip(void) {
    if (s_hasMessage) r2gpu_print("%s", s_message), s_hasMessage = 0;
    uint32_t* p = r2gpu_reserve(16);
    *p++ = R2_M(NV097_WAIT_FOR_IDLE, 1);
    *p++ = 0;
    *p++ = R2_M(NV20_TCL_PRIMITIVE_3D_PARAMETER_A, 1);
    *p++ = (uint32_t)s_back;
    *p++ = R2_M(NV20_TCL_PRIMITIVE_3D_FIRE_INTERRUPT, 1);
    *p++ = PB_FINISHED;  // pbkit's handler queues the buffer for the next vertical blank
    *p++ = R2_M(NV097_FLIP_INCREMENT_WRITE, 1);
    *p++ = 0;
    *p++ = R2_M(NV097_FLIP_STALL, 1);  // the GPU waits here while the next buffer is on screen
    *p++ = 0;
    *p++ = R2_M(NV20_TCL_PRIMITIVE_3D_FIRE_INTERRUPT, 1);
    *p++ = MARK_START;
    r2gpu_commit(p);
    r2gpu_kick();
    s_back = (s_back + 1) % r2gpu_cfg.buffers;
}

static void setContext(DWORD inst) {  // all of memory
    VIDEOREG(NV_PRAMIN + (inst << 4) + 0x08) = 3;
    VIDEOREG(NV_PRAMIN + (inst << 4) + 0x0C) = 3;
    VIDEOREG(NV_PRAMIN + (inst << 4) + 0x00) = DMA_CLASS_3D | 0x0000B000;
    VIDEOREG(NV_PRAMIN + (inst << 4) + 0x04) = MAXRAM;
}

int r2gpu_init(const R2GpuConfig* cfg) {
    r2gpu_cfg = *cfg;
    pb_size(cfg->pushBytes);
    if (cfg->bytesPerPixel == 2) pb_set_color_format(NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5, false);
    const int r = pb_init();
    if (r) return r;
    while (pb_busy()) {}

    r2gpu_colorPitch = pb_FBSize / cfg->height;  // (the tile's pitch)
    r2gpu_zetaPitch = pb_DSSize / cfg->height;
    memset((void*)pb_FBAddr[0], 0, pb_FBSize * cfg->buffers);
    pb_assign_tile(0, pb_FrameBuffersAddr & 0x03FFFFFF, (pb_FBSize * cfg->buffers + 0x3FFF) & ~0x3FFFu, r2gpu_colorPitch, 0, 0, 0);
    setContext(pb_DmaChID9Inst);
    setContext(pb_DmaChID10Inst);
    setContext(pb_DmaChID11Inst);

    s_head = s_w = s_kicked = pb_Put;
    // (pb_Put has moved during the setup: the ring starts at the buffer's head, once around)
    s_head = pb_Head;
    s_end = pb_Tail - 8;
    s_limit = s_end;
    s_mark = (volatile uint32_t*)pb_DmaBuffer8;
    *s_mark = 0;

    uint32_t* p = r2gpu_reserve(32);
    *p++ = R2_M(NV097_SET_CONTEXT_DMA_COLOR, 2);
    *p++ = 9;
    *p++ = 10;
    *p++ = R2_M(NV097_SET_FLIP_READ, 3);
    *p++ = 0;
    *p++ = 1;
    *p++ = cfg->buffers;
    r2gpu_commit(p);
    r2gpu_kick();
    KeInitializeTimerEx(&s_sampleTimer, SynchronizationTimer);
    KeInitializeDpc(&s_sampleDpc, sample, NULL);
    LARGE_INTEGER due;
    due.QuadPart = -10000;
    KeSetTimerEx(&s_sampleTimer, due, 1, &s_sampleDpc);
    return 0;
}
