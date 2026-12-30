// The log of the original Xbox build, made for a console with nobody watching: E:\RedTwo\red_two.log
// (the run before it: red_two_last.log). Lines go to a buffer; a thread of its own writes them out
// and has the file system put them on the disk twice a second, while booting at once. The same
// thread watches the frames: when none comes for a while it writes down what the program was doing
// (step), what the GPU was doing and where the game thread stood.
#include <windows.h>
#include <hal/debug.h>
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
namespace gfx {
u64 frames();
}
namespace xbox {
namespace {

HANDLE s_file = INVALID_HANDLE_VALUE;
bool s_serial = false, s_screen = true, s_atOnce = true;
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
PKTHREAD s_gameThread = nullptr;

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

void stalled(u32 seconds) {
    const u32 now = GetTickCount();
    logf("stall", "no new picture for %u s; last: %s %X, %u ms ago", seconds, s_now.what ? s_now.what : "-", s_now.value, now - s_now.tick);
    for (u32 i = s_stepCount > 12 ? s_stepCount - 12 : 0; i < s_stepCount; i++) {
        const Step& s = s_steps[i % 16];
        logf("stall", "  %u ms ago: %s %X", now - s.tick, s.what, s.value);
    }
    char gpu[200];
    r2gpu_state(gpu, sizeof gpu);
    logf("stall", "GPU: %s", gpu);
    logf("stall", "guest: in %s, called from %08X; stack %08X", describeAddr(curCtx().curFn).c_str(), curCtx().lr, curCtx().r[1]);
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
    dumpThreads();
}

DWORD __stdcall diagThread(void*) {
    u64 frames = 0;
    u32 since = GetTickCount(), errors = 0;
    int told = 0;
    for (;;) {
        Sleep(500);
        for (; errors != r2gpu_errorCount; errors++) {
            if (r2gpu_errorCount - errors > 16) errors = r2gpu_errorCount - 16;
            const R2GpuError& e = r2gpu_errors[errors & 15];
            if (errors < 200) logf("gpu", "error %u: source %X, class %X, method %04X, data %08X", errors + 1, e.source, e.cls, e.method, e.data);
        }
        const u32 now = GetTickCount();
        if (const u64 f = gfx::frames(); f != frames || !f) {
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

void step(const char* what, u32 value) {
    const u32 t = GetTickCount();
    s_steps[s_stepCount++ % 16] = {what, value, t};
    s_now.what = what, s_now.value = value, s_now.tick = t;
}
void at(const char* what, u32 value) { s_now.what = what, s_now.value = value, s_now.tick = GetTickCount(); }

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
    CreateDirectoryA("E:\\RedTwo", nullptr);
    DeleteFileA("E:\\RedTwo\\red_two_last.log");
    MoveFileA("E:\\RedTwo\\red_two.log", "E:\\RedTwo\\red_two_last.log");
    s_file = CreateFileA("E:\\RedTwo\\red_two.log", GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void logWatch() {
    s_gameThread = KeGetCurrentThread();
    if (HANDLE h = CreateThread(nullptr, 24 * 1024, diagThread, nullptr, 0, nullptr)) {
        SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL);  // (it hardly ever runs, but the game may leave no idle time)
        CloseHandle(h);
    }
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
    if (s_atOnce) writeOut(true);
}
void logAtOnce(bool on) { s_atOnce = on; }
void logFlush() { writeOut(true); }
void screenLog(bool on) { s_screen = on; }
bool screenLogs() { return s_screen; }

}  // namespace xbox
}  // namespace rt
