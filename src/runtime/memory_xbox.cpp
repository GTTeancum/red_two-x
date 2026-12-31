// Guest memory on the original Xbox (memory.cpp's counterpart there).
//
// The guest's effective addresses lie in the host's address space at a constant distance (g_base,
// ctx.h), as on the PC with R2_FASTMEM, so a guest load or store is one x86 instruction. The kernel
// has no call for that, but the program runs in ring 0: it writes the page tables itself.
//
//   guest                      host
//   7E000000 the VM region     2E000000  4 KiB pages mapped when touched (vm.cpp)
//   80000000 MEM1 and more     30000000  one physically contiguous block (kXboxLinear, ctx.h)
//   C0000000 the same          70000000
//   C8000000 registers         78000000  never mapped: the access is done by hand
//   E0000000 the locked cache  90000000
//
// What is not mapped faults, and the handler here (interrupt vector 14, before the kernel's) does
// what memory.cpp's SIGSEGV handler does: the game's pager for the VM region, ioRead / ioWrite for
// a register, zeros for reads past the end of MEM1 (which the game does). Any other fault, and the
// other exceptions of a broken program, end in the log with the registers.
//
// The block is contiguous so the GPU can read textures where the game has them (nv2a_tex.cpp), and
// aligned to 4 MiB so it can be mapped with 4 MiB pages: a Pentium III has 64 TLB entries for
// 4 KiB pages, 256 KiB of the game's memory, and a miss costs two reads.
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gen.h"
#include "runtime.h"
#include "savestate.h"
#include "../xbox/platform_xbox.h"

namespace rt {

static u8* s_block = nullptr;
static u8* s_stacks[kMaxFibers] = {};
alignas(4096) static u8 s_scratch[0x2000];  // reads past MEM1 (zeros), writes there (discarded)

u32 g_mem1Phys = 0;  // the block's physical address

// --- page tables --------------------------------------------------------------------------------
// The kernel maps them at 0xC0000000 (tables) and 0xC0300000 (directory) and leaves the addresses
// used here alone: programs and VirtualAlloc live at the bottom.
constexpr u32 kPresent = 1, kWritable = 2, kAccessed = 0x20, kDirty = 0x40, kLargePage = 0x80;
constexpr u32 kPage = kPresent | kWritable | kAccessed | kDirty;
inline volatile u32& pde(u32 va) { return reinterpret_cast<volatile u32*>(0xC0300000u)[va >> 22]; }
inline volatile u32& pte(u32 va) { return reinterpret_cast<volatile u32*>(0xC0000000u)[va >> 12]; }
inline void invlpg(u32 va) { __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory"); }

static u8* s_tables = nullptr;  // page tables, contiguous
static u32 s_tableCount = 0;
constexpr u32 kTables = 8 + 1 + 1 + 4 + 1;  // the VM region, the end of MEM1, the locked cache, past MEM1, xboxWriteCombined
static u32 s_lockedPhys = 0, s_zeroPhys = 0;

static bool newTable(u32 va) {  // an empty table for the 4 MiB around va
    if (pde(va) & kPresent) return !(pde(va) & kLargePage);
    if (s_tableCount == kTables) return false;
    u8* t = s_tables + 0x1000 * s_tableCount++;
    memset(t, 0, 0x1000);
    pde(va) = MmGetPhysicalAddress(t) | kPage;
    invlpg(u32(uintptr_t(&pte(va))) & ~0xFFFu);
    return true;
}

void xboxMapVm(u32 idx, const u8* host, bool writable) {
    const u32 va = kXboxGuest + kVmStart + (idx << 12);
    pte(va) = (g_mem1Phys + u32(host - s_block)) | (writable ? kPage : kPage & ~kWritable);
    invlpg(va);
}
void xboxUnmapVm(u32 idx, u32 count) {
    const u32 va = kXboxGuest + kVmStart + (idx << 12);
    for (u32 i = 0; i < count; i++) {
        if (!(pte(va + (i << 12)) & kPresent)) continue;
        pte(va + (i << 12)) = 0;
        invlpg(va + (i << 12));
    }
}

// Guest memory the game leaves alone once more, write-combined (as the kernel maps the page "like"): for
// the GPU to read. Nobody may use the first mapping from here on.
u32* xboxWriteCombined(u32 phys, u32 bytes, const void* like) {
    const u32 va = 0x2DC00000u;  // (before the range memInit took)
    VirtualAlloc(reinterpret_cast<void*>(uintptr_t(va)), 0x400000, MEM_RESERVE, PAGE_READWRITE);
    const u32 how = pte(u32(uintptr_t(like))) & 0x1F;
    if (bytes > 0x400000 || !(how & kPresent) || pde(va) & kPresent || !newTable(va)) return nullptr;
    __asm__ volatile("wbinvd");
    for (u32 off = 0; off < bytes; off += 0x1000) pte(va + off) = (g_mem1Phys + phys + off) | how, invlpg(va + off);
    return reinterpret_cast<u32*>(uintptr_t(va));
}

static void installHandlers();

bool memInit() {
    s_block = static_cast<u8*>(MmAllocateContiguousMemoryEx(kXboxLinear, 0, 0x03FFFFFF, 0x400000, PAGE_READWRITE));
    s_tables = static_cast<u8*>(MmAllocateContiguousMemoryEx(kTables * 0x1000, 0, 0x03FFFFFF, 0x1000, PAGE_READWRITE));
    void* locked = MmAllocateContiguousMemoryEx(0x10000, 0, 0x03FFFFFF, 0x1000, PAGE_READWRITE);
    if (!s_block || !s_tables || !locked) {
        logf("mem", "no contiguous memory for the guest");
        return false;
    }
    memset(s_block, 0, kXboxLinear);
    memset(locked, 0, 0x10000);
    memset(s_scratch, 0, sizeof s_scratch);
    g_mem1Phys = MmGetPhysicalAddress(s_block);
    s_lockedPhys = MmGetPhysicalAddress(locked);
    s_zeroPhys = MmGetPhysicalAddress(s_scratch);
    u32 cr0, cr4;
    __asm__ volatile("movl %%cr4, %0" : "=r"(cr4));
    // the addresses are ours, should the kernel think of using them
    void* at = reinterpret_cast<void*>(0x2E000000u);
    VirtualAlloc(at, 0x04000000, MEM_RESERVE, PAGE_READWRITE);
    for (u32 va = 0; va < 0x02000000; va += 0x400000)
        if (!newTable(kXboxGuest + kVmStart + va)) return false;
    const u32 whole = kXboxLinear & ~0x3FFFFFu;
    for (const u32 guest : {0x80000000u, 0xC0000000u}) {
        const u32 base = kXboxGuest + guest;
        for (u32 off = 0; off < whole; off += 0x400000) {
            if (pde(base + off) & kPresent) return false;
            pde(base + off) = (g_mem1Phys + off) | kPage | kLargePage;
            invlpg(base + off);
        }
        // the end shares one table: other memory follows the block
        if (guest == 0x80000000u) {
            if (!newTable(base + whole)) return false;
            for (u32 off = whole; off < kXboxLinear; off += 0x1000) pte(base + off) = (g_mem1Phys + off) | kPage, invlpg(base + off);
        } else {
            pde(base + whole) = pde(kXboxGuest + 0x80000000u + whole);
            invlpg(base + whole);
        }
    }
    if (!newTable(kXboxGuest + kLockedCache)) return false;
    for (u32 off = 0; off < 0x10000; off += 0x1000) pte(kXboxGuest + kLockedCache + off) = (s_lockedPhys + off) | kPage, invlpg(kXboxGuest + kLockedCache + off);
    s_block = g_base + 0x80000000u;  // (the large pages from here on)
    installHandlers();
    // read-only pages (vm.cpp: until the game has written to them) hold in ring 0 too (in one go: the
    // kernel changes other bits here when it switches threads)
    __asm__ volatile("pushfl\n\tcli\n\tmovl %%cr0, %0\n\torl $0x10000, %0\n\tmovl %0, %%cr0\n\tpopfl" : "=&r"(cr0));
    logf("mem", "guest memory: %u KiB at %p, physical %08X; CR0 %08X, CR4 %08X", kXboxLinear >> 10, s_block, g_mem1Phys, cr0, cr4);
    return true;
}

u32 g_memGen[0x2000];
void memWritten(u32 phys, u32 len) {
    if (!len) return;
    const u32 last = ((phys + len - 1) & 0x01FFFFFF) >> 12;
    for (u32 p = (phys & 0x01FFFFFF) >> 12; p <= last; p++) g_memGen[p]++;
}

u8* hpOther(u32 a) {
    if (a - 0xC0000000u < kXboxLinear || a - kLockedCache < 0x10000u) return g_base + a;
    memset(s_scratch, 0, sizeof s_scratch);
    return s_scratch + (a & 0xFFF);
}

u8* physPtr(u32 phys, u32 len) {
    phys &= 0x3FFFFFFF;
    if (phys >= kMem1Mapped || len > kMem1Mapped - phys) return nullptr;
    return s_block + phys;
}

// --- faults -----------------------------------------------------------------------------------------
struct TrapFrame {
    u32 r[8];  // edi esi ebp esp ebx edx ecx eax (pushal)
    u32 error, eip, cs, eflags;
};
u32 g_kernelWrites = 0, g_kernelWroteAt = 0, g_kernelWroteTo = 0;  // (diag_xbox.cpp tells)
extern "C" u32 r2_oldPageFault;
u32 r2_oldPageFault = 0;

// The loads and stores the compiler makes of a guest access: a byte, a halfword or a word moved
// between a register and memory (the byte swap is a separate instruction).
static bool emulateIo(TrapFrame& f, u32 guest) {
    static const u8 kReg[8] = {7, 6, 5, 4, 3, 2, 1, 0};  // x86 number -> f.r
    const u8* const at = reinterpret_cast<const u8*>(f.eip);
    const u8* p = at;
    bool w16 = false;
    if (*p == 0x66) w16 = true, p++;
    enum { Load, Store, StoreImm, None } k = None;
    int size = 4;
    bool sext = false;
    if (p[0] == 0x0F && (p[1] & 0xF6) == 0xB6) k = Load, size = p[1] & 1 ? 2 : 1, sext = p[1] & 8, p += 2;  // movzx, movsx
    else if (p[0] == 0x8A || p[0] == 0x8B) k = Load, size = p[0] & 1 ? (w16 ? 2 : 4) : 1, p++;
    else if (p[0] == 0x88 || p[0] == 0x89) k = Store, size = p[0] & 1 ? (w16 ? 2 : 4) : 1, p++;
    else if (p[0] == 0xC6 || p[0] == 0xC7) k = StoreImm, size = p[0] & 1 ? (w16 ? 2 : 4) : 1, p++;
    static int n = 0;
    if (n++ < 12)
        logf("mem", "register %08X reached through a pointer by the code at %p (%s)%s", guest, at, describeAddr(curCtx().curFn).c_str(),
             k == None ? "" : ": done by hand");
    if (k == None) return false;
    const u8 opcode = p[-1], modrm = *p++;
    const u32 reg = (modrm >> 3) & 7;
    u8 sib = 0;
    if ((modrm & 7) == 4) sib = *p++;
    if ((modrm >> 6) == 1) p += 1;
    else if ((modrm >> 6) == 2 || ((modrm >> 6) == 0 && ((modrm & 7) == 5 || ((modrm & 7) == 4 && (sib & 7) == 5)))) p += 4;
    // memory is big-endian: what the instruction moves is the register's value byte-swapped
    const auto swap = [&](u32 v) { return size == 4 ? __builtin_bswap32(v) : size == 2 ? __builtin_bswap16(u16(v)) : v & 0xFF; };
    if (k == Load) {
        u32 v = swap(ioRead(guest, size));
        const bool widens = opcode >= 0xB6;  // movzx, movsx
        if (sext) v = size == 2 ? u32(s32(s16(v))) : u32(s32(s8(v)));
        if (size == 4 || widens) f.r[kReg[reg]] = v;
        else if (size == 2) f.r[kReg[reg]] = (f.r[kReg[reg]] & 0xFFFF0000u) | v;
        else if (reg < 4) f.r[kReg[reg]] = (f.r[kReg[reg]] & ~0xFFu) | v;
        else f.r[kReg[reg - 4]] = (f.r[kReg[reg - 4]] & ~0xFF00u) | (v << 8);
    } else {
        u32 v;
        if (k == StoreImm) {
            v = 0;
            memcpy(&v, p, size_t(size));
            p += size;
        } else if (size == 1) {
            v = reg < 4 ? f.r[kReg[reg]] : f.r[kReg[reg - 4]] >> 8;
        } else {
            v = f.r[kReg[reg]];
        }
        ioWrite(guest, swap(v), size);
    }
    f.eip = u32(uintptr_t(p));
    return true;
}

[[noreturn]] static void crashed(const char* what, u32 address, const TrapFrame& f) {
    static bool again = false;
    if (again)  // (a fault in here)
        for (;;) KeGetCurrentIrql() < DISPATCH_LEVEL ? Sleep(1000) : (void)0;
    again = true;
    char stack[400], line[200];
    int n = 0;
    // (return addresses are likely among the words above the frame)
    const u32* sp = reinterpret_cast<const u32*>(&f + 1);
    const u32 lo = 0x00011000, hi = 0x01000000;  // (where an XBE's code is)
    for (int i = 0; i < 256 && n < 360; i++)
        if (!(uintptr_t(sp + i) & 0xFFF) && !MmIsAddressValid(const_cast<u32*>(sp + i))) break;  // (the end of the stack)
        else if ((sp[i] >= lo && sp[i] < hi) || sp[i] - 0x80010000u < 0x40000u) n += snprintf(stack + n, sizeof stack - size_t(n), " %08X", sp[i]);
    // on the screen first: the fault may have come in the middle of a disk write or an interrupt, where the log would wait for ever
    snprintf(line, sizeof line, "%s at %08X, address %08X, level %u", what, f.eip, address, unsigned(KeGetCurrentIrql()));
    xbox::stopped(line, stack);
    if (KeGetCurrentIrql() >= DISPATCH_LEVEL)
        for (;;) __asm__ volatile("pause");
    logf("crash", "eax %08X ebx %08X ecx %08X edx %08X esi %08X edi %08X ebp %08X esp %08X eflags %08X error %X", f.r[7], f.r[4], f.r[6], f.r[5], f.r[1],
         f.r[0], f.r[2], u32(uintptr_t(sp)), f.eflags, f.error);
    logf("crash", "stack:%s", stack);
    fatal("%s at %08X, address %08X, guest function %s", what, f.eip, address, describeAddr(curCtx().curFn).c_str());
}

extern "C" int r2_onPageFault(TrapFrame* f, u32 cr2) {
    const u32 guest = cr2 - kXboxGuest;
    if (isVm(guest)) {
        vmFault(guest, f->error & 2);
        return 1;
    }
    if (isIo(guest) && emulateIo(*f, guest)) return 1;
    const u32 phys = guest & 0x3FFFFFFF;
    if ((guest >> 30 == 2 || guest >> 30 == 3) && phys >= kXboxLinear && phys < 0x04000000 && newTable(cr2)) {
        static int n = 0;
        if (n++ < 8)
            logf("mem", "%s %08X, past the end of MEM1 (as on hardware: zeros, no fault) in %s", f->error & 2 ? "write to" : "read of", guest,
                 describeAddr(curCtx().curFn).c_str());
        memset(s_scratch, 0, 0x1000);
        pte(cr2) = s_zeroPhys | kPage;
        invlpg(cr2);
        return 1;
    }
    // The kernel's own code writing to a page that is read-only: with CR0.WP clear, as the kernel has it,
    // that goes through. (Not one of 4 MiB: none of those is read-only.)
    if ((f->error & 3) == 3 && f->eip >= 0x80000000u && (pde(cr2) & (kPresent | kLargePage)) == kPresent) {
        pte(cr2) = pte(cr2) | kWritable;
        invlpg(cr2);
        g_kernelWrites++, g_kernelWroteAt = f->eip, g_kernelWroteTo = cr2;
        return 1;
    }
    crashed(f->error & 2 ? "write fault" : "read fault", guest, *f);
}
extern "C" void r2_onTrap(TrapFrame* f, u32 vector) {
    if (vector == 1) {  // the kernel gives up: KeBugCheck(code), KeBugCheckEx(code, 1, 2, 3, 4)
        const u32* a = reinterpret_cast<const u32*>(f + 1);  // the return address, the arguments
        char why[128];
        snprintf(why, sizeof why, "the kernel stopped with code %X (%X %X %X %X), called from %08X", a[1], a[2], a[3], a[4], a[5], a[0]);
        crashed(why, a[1], *f);
    }
    crashed(vector == 0 ? "division error" : vector == 6 ? "invalid instruction" : "protection fault", vector, *f);
}

// The interrupted code's x87 and SSE state is set aside: the handler runs C++ and, for the pager,
// the game's own code, which may switch fibers (this stack is the fiber's own, so that works).
__asm__(R"(
    .text
    .p2align 4
_r2_pageFault:
    pushal
    movl %cr2, %ecx
    movl %esp, %esi
    subl $528, %esp
    andl $-16, %esp
    movl %esp, %edi
    fxsave (%edi)
    fninit
    movl $0x27F, -4(%esp)
    fldcw -4(%esp)
    cld
    testl $0x200, 44(%esi)
    jz 1f
    sti
1:  subl $8, %esp
    pushl %ecx
    pushl %esi
    call _r2_onPageFault
    fxrstor (%edi)
    movl %esi, %esp
    popal
    addl $4, %esp
    iretl
_r2_trap0:
    pushl $0
    pushal
    movl $0, %eax
    jmp 2f
_r2_trap1:
    pushl $0
    pushal
    xorl %eax, %eax
    movl %eax, %dr7
    movl $1, %eax
    jmp 2f
_r2_trap6:
    pushl $0
    pushal
    movl $6, %eax
    jmp 2f
_r2_trap13:
    pushal
    movl $13, %eax
2:  movl %esp, %esi
    andl $-16, %esp
    subl $8, %esp
    fninit
    cld
    sti
    pushl %eax
    pushl %esi
    call _r2_onTrap
    hlt
)");
extern "C" void r2_pageFault();
extern "C" void r2_trap0();
extern "C" void r2_trap1();
extern "C" void r2_trap6();
extern "C" void r2_trap13();

static void setVector(u32 vector, void (*handler)()) {
#pragma pack(push, 1)
    struct {
        u16 limit;
        u32 base;
    } idtr;
#pragma pack(pop)
    __asm__ volatile("sidt %0" : "=m"(idtr));
    volatile u32* e = reinterpret_cast<volatile u32*>(idtr.base + 8 * vector);
    const u32 a = u32(uintptr_t(handler));
    u32 flags;
    __asm__ volatile("pushfl\n\tpopl %0\n\tcli" : "=r"(flags));
    const u32 old = (e[0] & 0xFFFF) | (e[1] & 0xFFFF0000u);
    if (vector == 14) r2_oldPageFault = old;
    e[0] = (e[0] & 0xFFFF0000u) | (a & 0xFFFF);
    e[1] = (a & 0xFFFF0000u) | 0x8E00;  // an interrupt gate: CR2 is read before anything can interrupt
    __asm__ volatile("pushl %0\n\tpopfl" : : "r"(flags));
}
static void installHandlers() {
    setVector(14, r2_pageFault);
    setVector(0, r2_trap0);
    setVector(6, r2_trap6);
    // The processor's breakpoints on the kernel's last words: it would only halt, and the screen stay black
    setVector(1, r2_trap1);
    __asm__ volatile("movl %0, %%dr0\n\tmovl %1, %%dr1\n\tmovl %2, %%dr7" : : "r"(&KeBugCheck), "r"(&KeBugCheckEx), "r"(0x40A));
    setVector(13, r2_trap13);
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

// --- the DOL's own code: accesses that can be hardware registers (gen.h, R2_XBOX) ---------------
#define R2_XMEM(n, T)                                                   \
    R2_XCALL T ldX##n(u32 ea) {                                         \
        if (isIo(ea)) [[unlikely]] return T(ldSlow(ea, n / 8));         \
        return ldD##n(g_base, ea);                                      \
    }                                                                   \
    R2_XCALL void stX##n(u32 ea, T v) {                                 \
        if (isIo(ea)) [[unlikely]] {                                    \
            if ((ea & ~7u) == 0xCC008000u) return gp##n(v); /* (the troopers of the intro: a million bytes a second) */ \
            return stSlow(ea, v, n / 8);                                \
        }                                                               \
        stD##n(g_base, ea, v);                                          \
    }
R2_XMEM(8, u32)
R2_XMEM(16, u32)
R2_XMEM(32, u32)
R2_XMEM(64, u64)
#undef R2_XMEM

}  // namespace rt
