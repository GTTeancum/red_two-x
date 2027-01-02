// The original Xbox build's entry point and platform services (main.cpp's counterpart there).
//
// The program boots the game the way main.cpp does - disc, release, FST, DOL, threads - with
// the Xbox's own video setup, log and paths. The disc image (the player's own Rogue Leader, USA,
// revision 0: .iso, .gcm or .ciso) sits next to default.xbe (D:\), where the log goes too.
#include <hal/debug.h>
#include <hal/video.h>
#include <hal/xbox.h>
#include <nxdk/mount.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "../common/disc_image.h"
#include "discord.h"
#include "hw/gx_fifo.h"
#include "hw/musyx_dsp.h"
#include "mods.h"
#include "platform_xbox.h"
#include "runtime.h"
#include "savestate.h"
#include "settings.h"
#include "table.h"

extern "C" double atof(const char* s) { return strtod(s, nullptr); }  // (nxdk's C library has none)

// time(): the kernel's system time (100 ns since 1601, UTC) in Unix seconds (nxdk's gave 1963)
extern "C" time_t time(time_t* out) {
    LARGE_INTEGER t;
    KeQuerySystemTime(&t);
    const time_t v = time_t((t.QuadPart - 116444736000000000LL) / 10000000LL);
    if (out) *out = v;
    return v;
}

// --- platform -----------------------------------------------------------------------------
namespace rt::xbox {
const Video& video() {
    static const Video v = [] {
        Video r;
        const DWORD enc = XVideoGetEncoderSettings();
        r.widescreen = (enc & VIDEO_WIDESCREEN) != 0;
        r.pal = (enc & VIDEO_50Hz) != 0;
        // 480p (or 720p) only when the dashboard allows it (component cables and the setting)
        r.progressive = (enc & VIDEO_MODE_480P) != 0;
#ifdef R2_XBOX_720P
        if (enc & VIDEO_MODE_720P) r.hd720 = r.progressive = true, r.width = 1280, r.height = 720;
#endif
        return r;
    }();
    return v;
}

void videoInit() {
    const Video& v = video();
    // The mode itself: the kernel picks 480i, 480p or 720p from the AV pack and the dashboard
    // for the size asked; REFRESH_DEFAULT keeps the console's 60 Hz (NTSC) or the PAL-60 the
    // game asks for on a PAL console.
    if (!XVideoSetMode(v.width, v.height, 32, REFRESH_DEFAULT)) XVideoSetMode(640, 480, 32, REFRESH_DEFAULT);
}

std::string dataDir() { return "D:\\"; }
std::string saveDir() {
    static const std::string dir = [] {
        if (!nxIsDriveMounted('E')) nxMountDrive('E', "\\Device\\Harddisk0\\Partition1\\");
        char path[40];
        snprintf(path, sizeof path, "E:\\UDATA\\%08lX", CURRENT_XBE_HEADER->CertificateHeader->TitleID);
        CreateDirectoryA("E:\\UDATA", nullptr);
        CreateDirectoryA(path, nullptr);
        const DWORD is = GetFileAttributesA(path);
        const bool there = is != INVALID_FILE_ATTRIBUTES && (is & FILE_ATTRIBUTE_DIRECTORY);
        logf("disc", "saves go to %s%s", there ? path : "D:", there ? "" : " (no folder on E:)");
        return std::string(there ? path : "D:") + "\\";
    }();
    return dir;
}

void sleepForever() {
    for (;;) Sleep(1000);
}

}  // namespace rt::xbox

namespace rt {
using xbox::logWrite;

// every folder of a file's path (CreateDirectory makes one level at a time)
void xboxMakeDirs(const std::string& filePath) {
    for (size_t i = 3; i < filePath.size(); i++)
        if (filePath[i] == '\\' || filePath[i] == '/') CreateDirectoryA(filePath.substr(0, i).c_str(), nullptr);
}

int xboxTimeZoneBiasMinutes() {
    ULONG type = 0, value = 0, got = 0;
    // XC_TIMEZONE_BIAS (2): minutes west of UTC, as the dashboard sets it
    if (ExQueryNonVolatileSetting(2, &type, &value, sizeof value, &got) >= 0) return int(LONG(value));
    return 0;
}

namespace mods {
std::string userDir() { return xbox::saveDir(); }
}  // namespace mods

static u64 s_t0Tb = 0;

void logf(const char* tag, const char* fmt, ...) {
    char buf[1024];
    const double t = s_t0Tb ? double(tbNow() - s_t0Tb) / double(kTbClock) : 0.0;
    int n = snprintf(buf, sizeof buf, "[%8.3f %-6s] ", t, tag);
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof buf - n - 2, fmt, ap);
    va_end(ap);
    if (n > int(sizeof buf) - 2) n = int(sizeof buf) - 2;
    buf[n++] = '\n';
    logWrite(buf, size_t(n));
}

void fatal(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    xbox::stopped(buf, nullptr);
    logf("fatal", "%s", buf);
    const std::string trace = guestBacktrace();
    logf("fatal", "%s", trace.c_str());
    xbox::logFlush();
    for (;; Sleep(1000)) xbox::stopped(buf, trace.c_str());  // (again: the GPU may still change the picture shown)
}

void quit(int code) {
    logf("session", "quit (%d)", code);
    xbox::logFlush();
    XReboot();
    for (;;) Sleep(1000);
}

void printHostStack(FILE*, int) {}
bool envFlag(const char*) { return false; }

const char* symName(u32 addr) {
    if (!g_region) return nullptr;
    for (const SymName* s = g_region->names; s->name; s++)
        if (s->addr == addr) return s->name;
    return nullptr;
}

std::string describeAddr(u32 addr) {
    char buf[96];
    if (const char* n = symName(addr)) snprintf(buf, sizeof buf, "%08X (%s)", addr, n);
    else snprintf(buf, sizeof buf, "%08X", addr);
    return buf;
}

// --- disc (main.cpp's) -------------------------------------------------------------------
static const std::string* s_discPathForId = nullptr;
void setDiscPathForId(const std::string* path) { s_discPathForId = path; }
std::string currentGameId() { return *regionId() ? regionId() : "GSWE64"; }

static u32 be32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }

struct DiscFile {
    std::string path;
    u32 off, size;
};
static std::vector<DiscFile> s_files;

static void loadFst() {
    u8 hdr[0x440];
    if (!discRead(0, hdr, sizeof hdr)) return;
    const u32 fstOff = be32(hdr + 0x424), fstSize = be32(hdr + 0x428);
    std::vector<u8> fst(fstSize);
    if (!discRead(fstOff, fst.data(), fstSize)) return;
    const u32 n = be32(&fst[8]);
    const char* names = reinterpret_cast<const char*>(&fst[n * 12]);
    std::vector<std::pair<std::string, u32>> dirs{{"", n}};
    for (u32 i = 1; i < n; i++) {
        while (dirs.size() > 1 && i >= dirs.back().second) dirs.pop_back();
        const u8* e = &fst[i * 12];
        const std::string name = names + (be32(e) & 0xFFFFFF);
        const std::string path = dirs.back().first + name;
        if (e[0]) dirs.push_back({path + "/", be32(e + 8)});
        else s_files.push_back({path, be32(e + 4), be32(e + 8)});
    }
}

struct LevelRes {
    u64 begin, end;
    int level;
};
static std::vector<LevelRes> s_levels;

static void loadLevelDirs() {
    for (const DiscFile& f : s_files) {
        const std::string pre = "Rogue2/lvlPack", dir = ".dir";
        if (f.path.compare(0, pre.size(), pre) || f.path.size() < dir.size() ||
            f.path.compare(f.path.size() - dir.size(), dir.size(), dir) || f.size > (1u << 20))
            continue;
        const std::string datName = f.path.substr(0, f.path.size() - dir.size()) + ".dat";
        const DiscFile* dat = nullptr;
        for (const DiscFile& d : s_files)
            if (d.path == datName) dat = &d;
        std::string text(f.size, '\0');
        if (!dat || !discRead(f.off, text.data(), f.size)) continue;
        size_t at = text.find('\n');
        while (at != std::string::npos && at + 1 < text.size()) {
            const size_t end = text.find('\n', at + 1);
            const std::string line = text.substr(at + 1, end == std::string::npos ? std::string::npos : end - at - 1);
            at = end;
            char name[64];
            unsigned long long off = 0, len = 0;
            unsigned attrib = 0, depth = 0;
            if (sscanf(line.c_str(), "%63s %llu %llu %u %u", name, &off, &len, &attrib, &depth) != 5 || depth != 0 ||
                name[0] != 'l' || name[1] < '0' || name[1] > '9' || name[2] < '0' || name[2] > '9' || name[3])
                continue;
            if (off + len <= dat->size) s_levels.push_back({u64(dat->off) + off, u64(dat->off) + off + len, atoi(name + 1)});
        }
    }
    logf("disc", "%u level resources in Rogue2/lvlPack*.dat", unsigned(s_levels.size()));
}

static std::atomic<int> s_level{-1};
int discLevel() { return s_level.load(std::memory_order_relaxed); }
void discSetLevel(int level) {
    if (level == s_level.load(std::memory_order_relaxed)) return;
    s_level = level;
    if (level >= 0) logf("level", "level l%02d", level);
}
void discNoteRead(u64 off) {
    for (const LevelRes& l : s_levels)
        if (off >= l.begin && off < l.end) return discSetLevel(l.level);
}
std::string discFileAt(u64 off) {
    for (auto& f : s_files)
        if (off >= f.off && off < u64(f.off) + f.size) {
            char b[32];
            snprintf(b, sizeof b, "+0x%llX", (unsigned long long)(off - f.off));
            return f.path + b;
        }
    return "";
}

u32 peekGuest32(u32 a) {
    u8* p;
    if (isVm(a)) {
        p = g_vmRead[(a - kVmStart) >> 12];
        if (!p) return 0;
        p += a & 0xFFF;
    } else if (isMem1(a) || (a >= kPortArena && a < kPortArena + kPortArenaSize)) {
        p = hp(a);
    } else {
        return 0;
    }
    return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
}

void dumpThreads() {
    u32 t = peekGuest32(0x800000DC);
    for (int n = 0; t && n < 32; n++) {
        logf("thread", "%08X state %u prio %2u waits on %08X ctx lr %08X srr0 %08X", t, peekGuest32(t + 0x2C8) >> 16,
             peekGuest32(t + 0x2D0), peekGuest32(t + 0x2DC), peekGuest32(t + 0x84), peekGuest32(t + 0x198));
        t = peekGuest32(t + 0x2FC);
    }
}

namespace gfx {
void vblank();  // gfx_xbox.cpp
u64 frames();
}  // namespace gfx

u32 aramTouchedKiB();  // hw.cpp
u32 aramReadKiB(u32 retraces);

u32 fiberStackUsedKiB();  // threads.cpp (R2_XBOX)
static u32 s_frames = 0;
static u32 s_leastFree = ~0u;  // pages
namespace xbox { u32 leastFreeKiB() { return s_leastFree * 4; } }
void viFrameHook() {
    s_frames++;
    if (s_frames % 4 == 0) {
        MM_STATISTICS ms;
        ms.Length = sizeof ms;
        if (NT_SUCCESS(MmQueryStatistics(&ms))) s_leastFree = std::min(s_leastFree, u32(ms.AvailablePages));
    }
    gfx::vblank();
    if (s_frames % 300 == 0) {
        const GxStats& g = gxStats();
        MM_STATISTICS ms;
        ms.Length = sizeof ms;
        MmQueryStatistics(&ms);
        logf("perf", "vblank %u, frames %llu, %.1f s: fifo %llu bytes, %llu draws, %llu verts; %u KiB free, ARAM %u KiB (%u KiB read in the last half minute), stacks %u KiB",
             s_frames, (unsigned long long)gfx::frames(), double(tbNow() - s_t0Tb) / double(kTbClock), (unsigned long long)g.bytes,
             (unsigned long long)g.draws, (unsigned long long)g.vertices, unsigned(ms.AvailablePages * 4), aramTouchedKiB(), aramReadKiB(1800),
             fiberStackUsedKiB());

    }
}

// Load main.dol and set up low memory the way the IPL and apploader leave it (main.cpp's).
static u32 bootDisc() {
    u8 hdr[0x440];
    if (!discRead(0, hdr, sizeof hdr)) fatal("cannot read the disc header");
    if (memcmp(hdr, regionId(), 6) != 0) fatal("the disc changed: game ID %.6s, not %s", (const char*)hdr, regionId());
    if (hdr[7] != 0) fatal("unsupported disc revision %u (rev 0 is supported)", hdr[7]);
    const u32 dolOff = be32(hdr + 0x420), fstOff = be32(hdr + 0x424), fstSize = be32(hdr + 0x428), fstMax = be32(hdr + 0x42C);
    u8 dh[0x100];
    discRead(dolOff, dh, sizeof dh);
    for (int i = 0; i < 18; i++) {
        const u32 off = be32(dh + 4 * i), addr = be32(dh + 0x48 + 4 * i), size = be32(dh + 0x90 + 4 * i);
        if (!size) continue;
        logf("boot", "reading %08X, %u KiB", addr, size >> 10);
        if (!discRead(dolOff + off, hp(addr), size)) fatal("cannot read DOL section %d", i);
    }
    const u32 entry = be32(dh + 0xE0);
    const u32 fstAddr = (0x81800000u - fstMax) & ~0x1Fu;
    logf("boot", "reading the file table to %08X, %u KiB", fstAddr, fstSize >> 10);
    if (!discRead(fstOff, hp(fstAddr), fstSize)) fatal("cannot read the FST");
    const u32 bi2Addr = (fstAddr - 0x2000) & ~0x1Fu;
    discRead(0x440, hp(bi2Addr), 0x2000);
    memcpy(hp(0x80000000), hdr, 0x20);
    wr32(0x80000020, 0x0D15EA5E);
    wr32(0x80000024, 1);
    wr32(0x80000028, kMem1Size);
    wr32(0x8000002C, 3);
    wr32(0x80000030, 0);
    wr32(0x80000034, bi2Addr);
    wr32(0x80000038, fstAddr);
    wr32(0x8000003C, fstMax);
    wr32(0x800000CC, 0);
    wr32(0x800000D0, 0x01000000);
    wr32(0x800000EC, 0x81800000);
    wr32(0x800000F0, kMem1Size);
    wr32(0x800000F4, bi2Addr);
    wr32(0x800000F8, u32(kBusClock));
    wr32(0x800000FC, u32(kCpuClock));
    logf("boot", "DOL entry %08X, FST at %08X, arena high %08X", entry, fstAddr, bi2Addr);
    return entry;
}

static std::string findDisc() {
    const char* names[] = {"GSWE64.iso", "GSWE64.ciso", "GSWE64.gcm", "RogueLeader.iso", "RogueLeader.ciso", "game.iso", "game.ciso"};
    for (const char* n : names) {
        const std::string p = xbox::dataDir() + n;
        if (FILE* f = fopen(p.c_str(), "rb")) {
            fclose(f);
            return p;
        }
    }
    return "";
}

namespace gfx {
bool init(int argc, char** argv, std::string& disc, const std::string& discNote);
}
namespace input {
void init(bool pads);
}
namespace audio {
void init();
}
void hwInit();

}  // namespace rt

int main(int argc, char** argv) {
    using namespace rt;
    xbox::serialInit();
    xbox::logOpen();  // before anything that can go wrong
    // x87 at double precision, rounding to nearest: the PowerPC's doubles (a Pentium III has no
    // SSE2, so double math is x87's; its default extended precision would round differently)
    {
        unsigned short cw;
        __asm__ volatile("fnstcw %0" : "=m"(cw));
        cw = u16((cw & ~0x0F00) | 0x0200);
        __asm__ volatile("fldcw %0" : : "m"(cw));
        // SSE: results too small to be normal become zero (they would take the slow path)
        const unsigned csr = 0x9F80;
        __asm__ volatile("ldmxcsr %0" : : "m"(csr));
    }
    eventsInit();
    s_t0Tb = tbNow();
#ifndef R2_COMMIT
#define R2_COMMIT "unknown"
#endif
    logf("session", "build " R2_COMMIT "; kernel %u.%u.%u, hardware %02X, GPU %02X, MCP %02X, AV pack %u, encoder settings %08lX", XboxKrnlVersion.Major,
         XboxKrnlVersion.Minor, XboxKrnlVersion.Build, unsigned(XboxHardwareInfo.Flags), XboxHardwareInfo.GpuRevision, XboxHardwareInfo.McpRevision,
         unsigned(XVideoGetEncoderSettings() & 0xFF), XVideoGetEncoderSettings());
    logf("session", "started as %.*s", int(XeImageFileName->Length), XeImageFileName->Buffer);
    xbox::step("setting the video mode");
    xbox::videoInit();
    xbox::screenLog(true);
    xbox::logTell();
    xbox::logWatch(false);
    {
        const xbox::Video& v = xbox::video();
        MM_STATISTICS ms;
        ms.Length = sizeof ms;
        MmQueryStatistics(&ms);
        logf("session", "Red Two for the original Xbox: %dx%d %s%s%s, %u KiB free", v.width, v.height,
             v.hd720 ? "720p" : v.progressive ? "480p" : "480i", v.widescreen ? " 16:9" : " 4:3", v.pal ? " PAL" : "",
             unsigned(ms.AvailablePages * 4));
        logf("session", "%lu MiB of memory", ms.TotalPhysicalPages / 256);
    }
    xbox::step("guest memory");
    if (!memInit()) fatal("could not allocate the guest memory");
    xbox::step("looking for the disc image");
    std::string disc = findDisc();
    if (disc.empty()) fatal("no disc image: put your Rogue Leader (USA) disc image next to default.xbe as GSWE64.iso or GSWE64.ciso");
    setDiscPathForId(&disc);
    logf("disc", "%s", disc.c_str());
    xbox::step("starting the GPU");
    gfx::init(argc, argv, disc, "");
    xbox::step("starting USB");
    input::init(true);
    xbox::step("opening the disc image");
    if (!discOpen(disc)) fatal("cannot open the disc image %s", disc.c_str());
    {
        char id[8] = {};
        if (!discRead(0, id, 8)) fatal("cannot read the disc header");
        const RegionCode* r = findRegion(std::string(id, 6));
        if (!r) fatal("%.6s is not a release of Rogue Leader this program was built with (%s)", id, regionList().c_str());
        selectRegion(r);
    }
    loadFst();
    loadLevelDirs();
    xbox::step("the first thread's stack");
    Ctx* boot = nullptr;
    threadsInit(boot);
    Ctx& c = *boot;
    xbox::step("the game's program");
    const u32 entry = bootDisc();
    xbox::step("starting sound");
    audio::init();
    xbox::step("the GameCube's hardware");
    hwInit();
    clockInit();
    c.msr = 0x2032;
    logf("boot", "%u recompiled functions; jumping to %s", g_region->funcCount, describeAddr(entry).c_str());
    xbox::step("the game");
    xbox::logWatch(true);
    threadsRun(entry);
    return 0;
}

namespace rt {
u32 fiberStackLimit(u32 sp);  // memory_xbox.cpp
}

// nxdk's own failures say so in the log (and through fatal() on the screen) instead of printing
// into its frame buffer, which the renderer has replaced
extern "C" void _xbox_assert(const char* expression, const char* file, const char* function, unsigned long line) {
    rt::fatal("assertion failed: %s in %s (%s:%lu)", expression, function, file, line);
}
extern "C" void _cdecl _xlibc_check_stack(DWORD size, DWORD sp) {
    const PKTHREAD t = KeGetCurrentThread();
    if (size < sp && sp - size >= DWORD(uintptr_t(t->StackLimit)) && sp <= DWORD(uintptr_t(t->StackBase))) return;
    if (const DWORD low = rt::fiberStackLimit(sp); low && sp - size >= low) return;  // (threads.cpp's own stacks)
    static bool once = false;
    if (once) return;
    once = true;
    rt::fatal("stack overflow: %lu bytes asked for at %08lX, the stack ends at %08lX", size, sp, DWORD(uintptr_t(t->StackLimit)));
}
