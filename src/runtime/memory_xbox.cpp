// Guest memory on the original Xbox (memory.cpp's counterpart there).
//
// 64 MB and a 32-bit address space: no 4 GiB reservation. MEM1, its 1 MiB heap extension, the
// port arena and the pager's stack are one block (kXboxLinear, ctx.h), and g_base is that block
// minus 0x80000000, so g_base + a is right for a cached MEM1 address as the recompiled code and
// ctx.h compute it (32-bit pointer arithmetic wraps; built with -fno-strict-overflow). The
// uncached mirror (0xC0000000) and the locked cache (0xE0000000) are translated by hpOther;
// anything else - reads past the end of MEM1, which the game does (memory.cpp, pastMem1) -
// reads zeros from a scratch page and writes there go nowhere.
//
// The block is physically contiguous, so the GPU can read textures where the game has them
// (nv2a_tex.cpp), and aligned to 4 MiB, so it can be mapped with 4 MiB pages: a Pentium III has
// 64 TLB entries for 4 KiB pages, 256 KiB of the game's memory, and a miss costs two reads.
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#include <cstdlib>
#include <algorithm>
#include <cstring>

#include "gen.h"
#include "runtime.h"
#include "savestate.h"

namespace rt {

u8* g_base = nullptr;
u8* g_lockedCache = nullptr;
static u8* s_block = nullptr;
static u8* s_stacks[kMaxFibers] = {};
alignas(4096) static u8 s_scratch[0x2000];  // reads past MEM1 (zeros), writes there (discarded)

u32 g_mem1Phys = 0;  // the block's physical address; 0: it is not contiguous

// Maps [phys, phys + bytes) at va, 4 MiB aligned both, with large pages. The kernel leaves
// 0x90000000..0xAFFFFFFF unused, and the page directory is mapped at 0xC0300000.
static u8* mapLarge(u32 va, u32 phys, u32 bytes) {
    u32 cr4;
    __asm__ volatile("movl %%cr4, %0" : "=r"(cr4));
    volatile u32* pde = reinterpret_cast<volatile u32*>(0xC0300000u) + (va >> 22);
    const u32 n = (bytes + 0x3FFFFF) >> 22;
    for (u32 i = 0; i < n; i++)
        if (pde[i] & 1) return nullptr;
    if (!(cr4 & 0x10)) return nullptr;  // (PSE: the kernel sets it)
    for (u32 i = 0; i < n; i++) {
        pde[i] = (phys + (i << 22)) | 0xE3;  // present, writable, accessed, dirty, large
        __asm__ volatile("invlpg (%0)" : : "r"(va + (i << 22)) : "memory");
    }
    return reinterpret_cast<u8*>(va);
}

bool memInit() {
    void* m = MmAllocateContiguousMemoryEx(kXboxLinear, 0, 0x03FFFFFF, 0x400000, PAGE_READWRITE);
    if (m) {
        g_mem1Phys = MmGetPhysicalAddress(m);
        s_block = mapLarge(0x90000000u, g_mem1Phys, kXboxLinear);
        if (!s_block) s_block = static_cast<u8*>(m);
    } else {
        logf("mem", "no contiguous block for the guest's memory");
        s_block = static_cast<u8*>(VirtualAlloc(nullptr, kXboxLinear, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    g_lockedCache = static_cast<u8*>(VirtualAlloc(nullptr, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!s_block || !g_lockedCache) return false;
    memset(s_block, 0, kXboxLinear);
    g_base = reinterpret_cast<u8*>(reinterpret_cast<uintptr_t>(s_block) - 0x80000000u);
    logf("mem", "guest memory: %u KiB at %p, physical %08X (MEM1 + extension + port arena)", kXboxLinear >> 10, s_block, g_mem1Phys);
    return true;
}

u8* hpOther(u32 a) {
    if (a - 0xC0000000u < kXboxLinear) return g_base + (a - 0x40000000u);  // the uncached mirror
    if (a - kLockedCache < 0x10000u) return g_lockedCache + (a - kLockedCache);
    memset(s_scratch, 0, sizeof s_scratch);
    return s_scratch + (a & 0xFFF);
}

u8* physPtr(u32 phys, u32 len) {
    phys &= 0x3FFFFFFF;
    if (phys >= kMem1Mapped || len > kMem1Mapped - phys) return nullptr;
    return s_block + phys;
}

u8* fiberStackRegion() { return nullptr; }
u8* fiberStackCommit(int i) {
    if (i < 0 || i >= int(kMaxFibers)) return nullptr;
    if (!s_stacks[i]) {
        s_stacks[i] = static_cast<u8*>(VirtualAlloc(nullptr, kFiberStackSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (s_stacks[i]) memset(s_stacks[i], 0xA5, kFiberStackSize);  // (fiberStackUsedKiB measures what was used)
    }
    return s_stacks[i];
}
// the low end of the fiber stack sp is in; 0: it is in none
u32 fiberStackLimit(u32 sp) {
    for (u8* s : s_stacks)
        if (s && sp - u32(uintptr_t(s)) <= kFiberStackSize) return u32(uintptr_t(s));
    return 0;
}
// the deepest any fiber's stack went, in KiB (from the untouched fill)
u32 fiberStackUsedKiB() {
    u32 most = 0;
    for (u8* s : s_stacks) {
        if (!s) continue;
        u32 untouched = 0;
        while (untouched < kFiberStackSize && s[untouched] == 0xA5) untouched++;
        most = std::max(most, u32(kFiberStackSize) - untouched);
    }
    return most >> 10;
}

HostLayout hostLayout() { return {0, 0, u64(uintptr_t(g_base)), 0}; }

void memSaveState(state::Writer&) {}
void memLoadState(state::Reader&) {}

// --- the recompiled code's accesses that are not certainly MEM1 (gen.h, R2_XBOX) ------------
#define R2_XMEM(n, T, BS)                                                                          \
    R2_XCALL T ldX##n(u32 ea) {                                                                    \
        if (ea - 0x80000000u < kXboxLinear) [[likely]] return ldD##n(g_base, ea);                  \
        if (isVm(ea)) {                                                                            \
            const u8* p = g_vmRead[(ea - kVmStart) >> 12];                                         \
            if (p && (ea & 0xFFF) <= 0x1000u - n / 8) [[likely]] return ldD##n(p, ea & 0xFFF);     \
        }                                                                                          \
        return T(ldSlow(ea, n / 8));                                                               \
    }                                                                                              \
    R2_XCALL void stX##n(u32 ea, T v) {                                                            \
        if (ea - 0x80000000u < kXboxLinear) [[likely]] return stD##n(g_base, ea, v);               \
        if (isVm(ea)) {                                                                            \
            u8* p = g_vmWrite[(ea - kVmStart) >> 12];                                              \
            if (p && (ea & 0xFFF) <= 0x1000u - n / 8) [[likely]] return stD##n(p, ea & 0xFFF, v);  \
        }                                                                                          \
        stSlow(ea, v, n / 8);                                                                      \
    }
R2_XMEM(8, u32, )
R2_XMEM(16, u32, )
R2_XMEM(32, u32, )
R2_XMEM(64, u64, )
#undef R2_XMEM

}  // namespace rt
