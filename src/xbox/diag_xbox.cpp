// The log of the original Xbox build, made for a console with nobody watching: D:\red_two.log, D: being
// the folder the program was started from (the run before it: red_two_last.log). It is the first thing
// the program does, and it goes on without one where D: cannot be written (a real disc). Lines go to a buffer; a thread of its own writes them out
// and has the file system put them on the disk twice a second, while booting at once. The same
// thread watches the frames: when none comes for a while it writes down what the program was doing
// (step), what the GPU was doing and where the game thread stood. Where a log can't tell (the console
// hangs as a whole), the text goes onto the picture instead.
#include <algorithm>
#include <windows.h>
#include <hal/debug.h>
#include <nxdk/mount.h>
#include <xboxkrnl/xboxkrnl.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "nv2a_kit.h"
#include "platform_xbox.h"
#include "runtime.h"

namespace rt {
void dumpThreads();
extern u32 g_kernelWrites, g_kernelWroteAt, g_kernelWroteTo;  // memory_xbox.cpp
namespace gfx {
u64 frames();
}
namespace xbox {
namespace {

HANDLE s_file = INVALID_HANDLE_VALUE;
bool s_serial = false, s_screen = false, s_gpuUp = false, s_atOnce = true;
char s_where[96] = "no log";
char s_ring[32 * 1024];
u32 s_in = 0, s_out = 0;  // running counts
u32 s_lost = 0, s_written = 0;
constexpr u32 kMost = 8 * 1024 * 1024;  // the file does not grow past this
std::atomic<int> s_ringLock{0}, s_fileLock{0};

void take(std::atomic<int>& l) {
    while (l.exchange(1)) Sleep(1);  // (not 0: that gives way to threads of the same priority only)
}

inline void outb(unsigned short port, unsigned char v) { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port)); }

struct Step {
    const char* what;
    u32 value, tick;
};
Step s_steps[16];
u32 s_stepCount = 0;
volatile Step s_now;
PKTHREAD s_gameThread = nullptr, s_mainThread = nullptr, s_diagThread = nullptr;

void writeOut(bool toDisk) {
    take(s_fileLock);
    static char part[4096];
    bool any = false;
    for (;;) {
        take(s_ringLock);
        u32 n = s_in - s_out;
        if (n > sizeof part) n = sizeof part;
        for (u32 i = 0; i < n; i++) part[i] = s_ring[(s_out + i) % sizeof s_ring];
        s_out += n;
        s_ringLock = 0;
        if (!n) break;
        DWORD done;
        if (s_file != INVALID_HANDLE_VALUE && s_written < kMost) WriteFile(s_file, part, n, &done, nullptr), s_written += n, any = true;
    }
    if (any && toDisk) {
        IO_STATUS_BLOCK io;
        NtFlushBuffersFile(s_file, &io);
    }
    s_fileLock = 0;
}

// --- the screen, for a console that has got stuck -------------------------------------------------
// Each function below writes with screenText alone, so none of them can wait for anything.
char s_stopWhy[256], s_stopWhere[512];
volatile bool s_stop = false;

int screenWrapped(int row, const char* text, u32 color) {
    size_t n = strlen(text);
    for (const char* p = text; row < kScreenRows; p += 70, n -= 70) {
        screenText(row++, p, color);
        if (n <= 70) break;
    }
    return row;
}
void screenStopped() {
    int row = 0;
    screenText(row++, "Red Two has stopped. A photo of this screen helps.", 0xFFFFFF00);
    row = screenWrapped(row, s_stopWhy, 0xFFFFFFFF);
    char line[80];
    snprintf(line, sizeof line, "last step: %s %X", s_now.what ? s_now.what : "-", unsigned(s_now.value));
    screenText(row++, line);
    if (s_stopWhere[0]) row = screenWrapped(row, s_stopWhere, 0xFFC0C0C0);
    screenText(row, "");
}

// The clock interrupt comes a thousand times a second whatever the threads do. Ours counts, and once a
// second looks whether the watching thread (s_beat) still runs. If neither that nor a new picture has come for
// a while, the console hangs in the kernel, in an interrupt or in a disk access, and no log can
// tell: the screen does, with where the processor was interrupted.
volatile u32 s_beat = 0;
struct Interrupted {
    u32 r[8], eip, cs, eflags;  // pushal's; the frame of the interrupt
};
extern "C" void r2_onSecond(const Interrupted* f) {
    static u32 beat = 0, quiet = 0;
    static u64 frames = 0;
    if (beat != s_beat || frames != gfx::frames()) {
        beat = s_beat, frames = gfx::frames(), quiet = 0;
        return;
    }
    if (s_stop) {
        if (++quiet > 1) screenStopped();
        return;
    }
    if (++quiet < 8) return;
    static char line[80];
    int row = 0;
    snprintf(line, sizeof line, "The console hangs (%u s). A photo of this screen helps.", unsigned(quiet));
    screenText(row++, line, 0xFFFFFF00);
    snprintf(line, sizeof line, "last step: %s %X", s_now.what ? s_now.what : "-", unsigned(s_now.value));
    screenText(row++, line);
    snprintf(line, sizeof line, "at %08X flags %08X level %u  log lock %d %d", unsigned(f->eip), unsigned(f->eflags), unsigned(KeGetCurrentIrql()),
             int(s_ringLock), int(s_fileLock));
    screenText(row++, line);
    snprintf(line, sizeof line, "eax %08X ebx %08X ecx %08X edx %08X", unsigned(f->r[7]), unsigned(f->r[4]), unsigned(f->r[6]), unsigned(f->r[5]));
    screenText(row++, line);
    snprintf(line, sizeof line, "esi %08X edi %08X ebp %08X esp %08X", unsigned(f->r[1]), unsigned(f->r[0]), unsigned(f->r[2]), unsigned(uintptr_t(f + 1)));
    screenText(row++, line);
    const auto reg = [](u32 a) { return unsigned(*reinterpret_cast<volatile u32*>(0xFD000000u + a)); };
    snprintf(line, sizeof line, "GPU: %08X %08X %08X %08X %08X errors %u", reg(0x100), reg(0x2100), reg(0x400100), reg(0x400108), reg(0x400700), unsigned(r2gpu_errorCount));
    screenText(row++, line);
    snprintf(line, sizeof line, "kernel writes %u at %08X to %08X", unsigned(g_kernelWrites), unsigned(g_kernelWroteAt), unsigned(g_kernelWroteTo));
    screenText(row++, line);
    // likely return addresses: the program's code and the kernel's
    const auto stack = [&](const u32* sp, const char* name) {
        int n = snprintf(line, sizeof line, "%s", name), rows = 0;
        for (int i = 0; i < 400 && rows < 4; i++) {
            if (!(uintptr_t(sp + i) & 0xFFF) && !MmIsAddressValid(const_cast<u32*>(sp + i))) break;
            if ((sp[i] < 0x11000 || sp[i] >= 0x00600000) && sp[i] - 0x80010000u >= 0x40000u) continue;
            n += snprintf(line + n, sizeof line - size_t(n), " %X", unsigned(sp[i]));
            if (n > 60) screenText(row++, line), n = snprintf(line, sizeof line, " "), rows++;
        }
        if (n > 1) screenText(row++, line);
    };
    stack(reinterpret_cast<const u32*>(f + 1), "stack:");
    if (s_mainThread && s_mainThread != KeGetCurrentThread() && s_mainThread->KernelStack) stack(static_cast<const u32*>(s_mainThread->KernelStack), "main:");
    if (s_diagThread && s_diagThread != KeGetCurrentThread() && s_diagThread->KernelStack) stack(static_cast<const u32*>(s_diagThread->KernelStack), "log:");
    screenText(row, "");
}

// Where the processor is, every sixth millisecond: the log gets it twice a minute (tools/xbox_prof.py with the
// build's map tells the functions)
constexpr u32 kSamples = 5000;
extern "C" u32 r2_samples[kSamples], r2_sampleCount, r2_sampleWait;
u32 r2_samples[kSamples], r2_sampleCount = 0, r2_sampleWait = 6;
void tellSamples() {
    if (r2_sampleCount < kSamples) return;
    for (u32& a : r2_samples) a >>= 7;  // pieces of 128 bytes
    std::sort(r2_samples, r2_samples + kSamples);
    char line[200];
    int n = 0;
    for (u32 i = 0; i < kSamples;) {
        u32 k = i;
        while (k < kSamples && r2_samples[k] == r2_samples[i]) k++;
        n += snprintf(line + n, sizeof line - size_t(n), k - i > 1 ? " %X*%u" : " %X", unsigned(r2_samples[i]), unsigned(k - i));
        i = k;
        if (n > 180 || i == kSamples) logf("prof", "%s", line), n = 0, writeOut(true);
    }
    r2_sampleCount = 0;
}

extern "C" u32 r2_oldClock, r2_clockLeft;
u32 r2_oldClock = 0, r2_clockLeft = 1000;
extern "C" void r2_clock();
// (the floating-point state may be another thread's, with CR0.TS set: kept as it is)
__asm__(R"(
    .text
    .p2align 4
_r2_clock:
    decl _r2_sampleWait
    jnz 2f
    movl $6, _r2_sampleWait
    cmpl $5000, _r2_sampleCount
    jae 2f
    pushl %eax
    pushl %ecx
    movl 8(%esp), %eax
    movl _r2_sampleCount, %ecx
    movl %eax, _r2_samples(,%ecx,4)
    incl _r2_sampleCount
    popl %ecx
    popl %eax
2:  decl _r2_clockLeft
    jz 1f
    jmp *_r2_oldClock
1:  movl $1000, _r2_clockLeft
    pushal
    cld
    movl %esp, %esi
    movl %cr0, %ebx
    clts
    subl $512, %esp
    andl $-16, %esp
    fxsave (%esp)
    fninit
    movl %esp, %edi
    subl $12, %esp
    pushl %esi
    call _r2_onSecond
    fxrstor (%edi)
    movl %ebx, %cr0
    movl %esi, %esp
    popal
    jmp *_r2_oldClock
)");
void clockWatch() {
#pragma pack(push, 1)
    struct {
        u16 limit;
        u32 base;
    } idtr;
#pragma pack(pop)
    KIRQL level;
    const u32 vector = HalGetInterruptVector(0, &level);  // the timer
    __asm__ volatile("sidt %0" : "=m"(idtr));
    if (vector < 0x20 || vector * 8 + 7 > idtr.limit) return;
    volatile u32* e = reinterpret_cast<volatile u32*>(idtr.base + 8 * vector);
    const u32 old = (e[0] & 0xFFFF) | (e[1] & 0xFFFF0000u);
    if (old < 0x80000000u) return;  // (not the kernel's: leave it)
    r2_oldClock = old;
    const u32 a = u32(uintptr_t(&r2_clock));
    __asm__ volatile("pushfl\n\tcli" : : : "memory");
    e[0] = (e[0] & 0xFFFF0000u) | (a & 0xFFFF);
    e[1] = (a & 0xFFFF0000u) | (e[1] & 0xFFFF);
    __asm__ volatile("popfl" : : : "memory");
}

void stalled(u32 seconds) {
    const u32 now = GetTickCount();
    // on the screen before the log: the disk may be what hangs
    {
        char line[80];
        snprintf(line, sizeof line, "No new picture for %u s. The log has more: red_two.log", unsigned(seconds));
        screenText(0, line, 0xFFFFFF00);
        snprintf(line, sizeof line, "last step: %s %X, %u ms ago", s_now.what ? s_now.what : "-", unsigned(s_now.value), unsigned(now - s_now.tick));
        screenText(1, line);
    }
    logf("stall", "no new picture for %u s; last: %s %X, %u ms ago", seconds, s_now.what ? s_now.what : "-", s_now.value, now - s_now.tick);
    for (u32 i = s_stepCount > 12 ? s_stepCount - 12 : 0; i < s_stepCount; i++) {
        const Step& s = s_steps[i % 16];
        logf("stall", "  %u ms ago: %s %X", now - s.tick, s.what, s.value);
    }
    static char gpu[700];
    r2gpu_state(gpu, sizeof gpu);
    logf("stall", "GPU: %s", gpu);
    if (s_gameThread) logf("stall", "guest: in %s, called from %08X; stack %08X", describeAddr(curCtx().curFn).c_str(), curCtx().lr, curCtx().r[1]);
    if (s_gameThread) {  // (it is not running now: its registers are on its stack)
        const u32* sp = static_cast<const u32*>(s_gameThread->KernelStack);
        char text[400];
        int n = 0;
        for (int i = 0; i < 256 && n < 360; i++) {
            if (!(uintptr_t(sp + i) & 0xFFF) && !MmIsAddressValid(const_cast<u32*>(sp + i))) break;
            if (sp[i] >= 0x11000 && sp[i] < 0x01000000) n += snprintf(text + n, sizeof text - size_t(n), " %X", sp[i]);
        }
        logf("stall", "code on the game thread's stack:%s", n ? text : " -");
    }
    if (s_gameThread) dumpThreads();
}

// what the GPU refused since the last look (any thread; two at once may tell one twice)
void tellErrors() {
    static u32 told = 0;
    while (told != r2gpu_errorCount) {
        if (r2gpu_errorCount - told > 16) told = r2gpu_errorCount - 16;
        const R2GpuError e = r2gpu_errors[told & 15];
        told++;
        if (told < 200) logf("gpu", "refused command %u: source %X, class %X, method %04X, data %08X", told, e.source, e.cls, e.method, e.data);
    }
}

DWORD __stdcall diagThread(void*) {
    s_diagThread = KeGetCurrentThread();
    u64 frames = 0;
    u32 since = GetTickCount();
    int told = 0;
    for (;;) {
        Sleep(500);
        s_beat = s_beat + 1;
        tellErrors();
        tellSamples();
        static u32 kernelWrites = 0;
        if (kernelWrites != g_kernelWrites && kernelWrites < 20) {
            kernelWrites = g_kernelWrites;
            logf("mem", "the kernel wrote to %u read-only pages, last at %08X to %08X", kernelWrites, g_kernelWroteAt, g_kernelWroteTo);
        }
        const u32 now = GetTickCount();
        if (const u64 f = gfx::frames(); f != frames) {
            if (told) logf("stall", "going on after %u ms", now - since);
            frames = f, since = now, told = 0;
        } else {
            const u32 s = (now - since) / 1000;
            if ((s >= 10 && told == 0) || (s >= 30 && told == 1)) told++, stalled(s);
        }
        writeOut(true);
    }
}

}  // namespace

// One counter for the instructions, the other goes round the events that tell where the cycles went.
namespace {
struct Event {
    const char* name;
    u32 select;
    bool cycles;
};
const Event kEvents[] = {
    {"cycles waiting for code", 0x86, true},        // IFU_MEM_STALL
    {"L2 cache lines read in", 0x24, false},        // L2_LINES_IN
    {"cycles with data misses open", 0x48, true},   // DCU_MISS_OUTSTANDING
    {"code cache misses", 0x81, false},             // IFU_IFETCH_MISS
    {"cycles with no room to go on", 0xA2, true},   // RESOURCE_STALLS
    {"data cache lines read in", 0x45, false},      // DCU_LINES_IN
    {"code page misses", 0x85, false},              // ITLB_MISS
    {"wrong branch guesses", 0xC5, false},          // BR_MISS_PRED_RETIRED
};
struct Counts {
    u64 a, b;
};
u32 s_event = 0;
bool s_counting = false;
Counts s_from{}, s_waitFrom{}, s_waited{};
void setEvent() {
    const auto wr = [](u32 msr, u32 v) { __asm__ volatile("wrmsr" : : "c"(msr), "a"(v), "d"(0)); };
    wr(0x187, 0x00030000 | kEvents[s_event].select);  // (counting in user and kernel mode)
    wr(0x186, 0x00430000 | 0xC0);                     // INST_RETIRED; its enable bit is both counters'
}
Counts counts() {
    const auto rd = [](u32 msr) {
        u32 lo, hi;
        __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
        return u64(hi & 0xFF) << 32 | lo;
    };
    return {rd(0xC1), rd(0xC2)};
}
u64 since(u64 now, u64 then) { return (now - then) & 0xFFFFFFFFFFull; }
}  // namespace

void perfIdle(bool over) {
    if (!s_counting) return;
    const Counts n = counts();
    if (over) s_waited.a += since(n.a, s_waitFrom.a), s_waited.b += since(n.b, s_waitFrom.b);
    else s_waitFrom = n;
}

void perfReport(u32 frames, u32 workUs) {
    if (s_counting && frames && workUs) {
        const Counts n = counts();
        const u64 a = since(n.a, s_from.a) - s_waited.a, b = since(n.b, s_from.b) - s_waited.b;
        const Event& e = kEvents[s_event];
        const double cycles = double(workUs) * 733.333;
        if (since(n.a, s_from.a) >= 1000)
            logf("time", "a frame: %u instructions, %.2f cycles each; %s: %.1f %s", u32(a / frames), cycles / double(a ? a : 1), e.name,
                 e.cycles ? 100.0 * double(b) / cycles : 1000.0 * double(b) / double(a ? a : 1), e.cycles ? "% of the time" : "per 1000 instructions");
        s_event = (s_event + 1) % (sizeof kEvents / sizeof *kEvents);
    }
    setEvent();
    s_counting = true;
    s_waited = {};
    s_from = counts();
}

void step(const char* what, u32 value) {
    const u32 t = GetTickCount();
    s_steps[s_stepCount++ % 16] = {what, value, t};
    s_now.what = what, s_now.value = value, s_now.tick = t;
    if (s_atOnce) logf("step", "%s", what);
}
void at(const char* what, u32 value) {
    s_now.what = what, s_now.value = value, s_now.tick = GetTickCount();
    if (!s_atOnce) return;
    tellErrors();
    if (value < 8 || value % 16 < 2) logf("step", "%s %u", what, value);
}

// XEMU's Super I/O serial port (-device lpc47m157 -serial file:...): enabled in R2_XBOX_SERIAL
// builds only (a retail console has no such chip, and the ports would reach nothing there).
void serialInit() {
#ifdef R2_XBOX_SERIAL
    for (unsigned short cfg : {0x2E, 0x4E}) {
        outb(cfg, 0x55);
        outb(cfg, 0x07), outb(cfg + 1, 0x04);  // device 4: serial port 1
        outb(cfg, 0x60), outb(cfg + 1, 0x03);
        outb(cfg, 0x61), outb(cfg + 1, 0xF8);  // at 0x3F8
        outb(cfg, 0x30), outb(cfg + 1, 0x01);  // activate
        outb(cfg, 0xAA);
    }
    s_serial = true;
#endif
}

void logOpen() {
    struct {
        const char *log, *last;
    } const kPlaces[] = {{"D:\\red_two.log", "D:\\red_two_last.log"}, {"E:\\red_two.log", "E:\\red_two_last.log"}};
    DWORD why[2] = {};
    for (int i = 0; i < 2 && s_file == INVALID_HANDLE_VALUE; i++) {
        if (i && !nxIsDriveMounted('E')) nxMountDrive('E', "\\Device\\Harddisk0\\Partition1\\");
        DeleteFileA(kPlaces[i].last);
        MoveFileA(kPlaces[i].log, kPlaces[i].last);
        s_file = CreateFileA(kPlaces[i].log, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (s_file == INVALID_HANDLE_VALUE) why[i] = GetLastError();
        else snprintf(s_where, sizeof s_where, "log: %s%s", kPlaces[i].log, i ? " (D: cannot be written)" : "");
    }
    if (s_file == INVALID_HANDLE_VALUE) snprintf(s_where, sizeof s_where, "no log: D: gave error %lu, E: %lu", why[0], why[1]);
    logf("log", "%s", s_where);
}
void logTell() {
    if (s_file != INVALID_HANDLE_VALUE) return;
    logf("log", "%s", s_where);
    Sleep(4000);  // (time to read it on the screen: nothing else tells)
}

void logWatch(bool game) {
    if (game) {
        s_gameThread = KeGetCurrentThread();
        return;
    }
    s_mainThread = KeGetCurrentThread();
    if (HANDLE h = CreateThread(nullptr, 32 * 1024, diagThread, nullptr, 0, nullptr)) {
        SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL);  // (it hardly ever runs, but the game may leave no idle time)
        CloseHandle(h);
        clockWatch();
    }
}

void stopped(const char* why, const char* where) {
    snprintf(s_stopWhy, sizeof s_stopWhy, "%s", why);
    if (where) snprintf(s_stopWhere, sizeof s_stopWhere, "%s", where);
    s_stop = true;
    screenStopped();
}

void logWrite(const char* text, size_t len) {
    take(s_ringLock);
    if (s_serial)
        for (size_t i = 0; i < len; i++) outb(0x3F8, u8(text[i]));
    if (len <= sizeof s_ring - (s_in - s_out)) {
        for (size_t i = 0; i < len; i++) s_ring[(s_in + i) % sizeof s_ring] = text[i];
        s_in += u32(len);
    } else {
        s_lost++;
    }
    s_ringLock = 0;
    if (s_screen) debugPrint("%.*s", int(len), text);
    // (180 lines about first uses of the GameCube's registers wait for the next line: at 16 ms each they held the start up by 3 s)
    const bool minor = len > 12 && !memcmp(text + 10, "io ", 3);
    if (!s_screen && !minor && s_gpuUp && !s_stop && !gfx::frames() && len < 200) {  // the renderer has the screen and no picture yet
        static int row = 0;
        char line[201];
        memcpy(line, text, len), line[len] = 0;
        screenText(row, line), row = (row + 1) % kScreenRows, screenText(row, "");
    }
    if (s_atOnce && !minor) writeOut(true);
}
void logAtOnce(bool on) { s_atOnce = on; }
void logFlush() { writeOut(true); }
void screenLog(bool on) {
    if (s_screen && !on) s_gpuUp = true;
    s_screen = on;
}
bool screenLogs() { return s_screen; }

}  // namespace xbox
}  // namespace rt
