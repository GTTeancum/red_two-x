// Controllers on the original Xbox (input.cpp's counterpart): nxdk's USB stack read directly.
//
// A thread of its own runs the USB hubs' polling (enumeration waits for hundreds of ms when a
// controller is plugged in); a controller's reports come by interrupt transfer into its slot, and
// poll() only turns the newest ones into the GameCube pads the SI model serves.
//
// Buttons go by their labels (A, B, X, Y are the same letters on both pads), START is START, the
// White and Black buttons are Z. The triggers are analog over their travel and press the
// GameCube trigger's click (full boost, full brake) at the end of it.
#include <usbh_lib.h>
#include <hub.h>
#include <windows.h>
#include <xid_driver.h>
#include <xboxkrnl/xboxkrnl.h>
#include <nxdk/xbe.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "hw/gx_fifo.h"
#include "platform_xbox.h"
#include "runtime.h"

namespace rt {
extern volatile u64 g_cardWrittenTb;  // hw.cpp
namespace audio {
void stop();  // audio_xbox.cpp
}
}  // namespace rt

namespace rt::input {
namespace {

struct Slot {
    xid_dev_t* volatile dev = nullptr;
    alignas(4) volatile u8 raw[32] = {};
    volatile bool fresh = false;  // a report came since it was plugged in
    int port = -1;
    volatile u32 rumbleWant = 0;
    u32 rumbleSet = 0;
};
Slot s_slots[4];

// the console's port a controller is on: 0-3 left to right (nxdk's SDL xid_get_device_port)
int portOf(xid_dev_t* dev) {
    const bool hub = XboxHardwareInfo.Flags & XBOX_HW_FLAG_INTERNAL_USB_HUB;
    for (UDEV_T* u = dev->iface->udev; u;) {
        UDEV_T* parent = u->parent ? u->parent->iface->udev : nullptr;
        if ((hub && parent && !parent->parent) || (!hub && !u->parent)) {
            switch (u->port_num) {
            case 3: return 0;
            case 4: return 1;
            case 1: return 2;
            case 2: return 3;
            default: return -1;
            }
        }
        u = parent;
    }
    return -1;
}

void onReport(UTR_T* utr) {
    auto* dev = static_cast<xid_dev_t*>(utr->context);
    if (utr->status < 0 || !dev || !dev->user_data) return;
    auto* s = static_cast<Slot*>(dev->user_data);
    const u32 n = std::min<u32>(utr->xfer_len, sizeof s->raw);
    if (n >= 20) {
        memcpy(const_cast<u8*>(s->raw), utr->buff, n);
        s->fresh = true;
    }
    utr->xfer_len = 0;
    utr->bIsTransferDone = 0;
    usbh_int_xfer(utr);
}

void onConnect(xid_dev_t* dev, int) {
    if (dev->xid_desc.bType != XID_TYPE_GAMECONTROLLER) return;
    int port = portOf(dev);
    if (port < 0 || s_slots[port].dev)
        for (port = 0; port < 4 && s_slots[port].dev;) port++;
    if (port >= 4) return;
    Slot& s = s_slots[port];
    s.fresh = false;
    s.rumbleSet = 0;
    dev->user_data = &s;
    s.dev = dev;
    usbh_xid_read(dev, 0, reinterpret_cast<void*>(onReport));
    logf("input", "controller in port %d (%04x:%04x)", port + 1, dev->idVendor, dev->idProduct);
}
void onDisconnect(xid_dev_t* dev, int) {
    for (int i = 0; i < 4; i++)
        if (s_slots[i].dev == dev) {
            s_slots[i].dev = nullptr;
            s_slots[i].fresh = false;
            dev->user_data = nullptr;
            logf("input", "controller in port %d unplugged", i + 1);
        }
}

// In-Game Reset: both triggers, Back and Black, on any controller, go back to the dashboard from anywhere (the same buttons
// and the same way as in Perfect-Dark-X: softmods watch for them in Microsoft's controller library, which is not in here).
// This runs in the controllers' own thread, so it works when the game itself is stuck.
volatile bool s_resetTest = false;  // (test builds: RESET in input.txt)
bool resetAsked() {
    for (const Slot& s : s_slots)
        if (s.dev && s.fresh && s.raw[10] >= 0x80 && s.raw[11] >= 0x80 && (s.raw[2] & 0x20) && s.raw[8] > 0x20) return true;
    return s_resetTest;
}
void toDashboard() {
    logf("input", "In-Game Reset: back to the dashboard");
    // a save that is being written gets its time
    for (int i = 0; i < 150 && g_cardWrittenTb && tbNow() - g_cardWrittenTb < kTbClock / 2; i++) Sleep(20);
    for (Slot& s : s_slots)
        if (xid_dev_t* dev = s.dev; dev && s.rumbleSet) usbh_xid_rumble(dev, 0, 0);
    audio::stop();
    xbox::logFlush();
    constexpr u32 kPage = 0x1000;
    if (!LaunchDataPage) LaunchDataPage = static_cast<PLAUNCH_DATA_PAGE>(MmAllocateContiguousMemory(kPage));
    if (!LaunchDataPage) HalReturnToFirmware(HalRebootRoutine);
    MmPersistContiguousMemory(LaunchDataPage, kPage, TRUE);
    memset(LaunchDataPage, 0, kPage);
    LaunchDataPage->Header.dwLaunchDataType = LDT_LAUNCH_DASHBOARD;
    LaunchDataPage->Header.dwTitleId = CURRENT_XBE_HEADER->CertificateHeader->TitleID;
    asm volatile("sfence; wbinvd" ::: "memory");  // (the page has to be in memory, not in the cache, when the console starts again)
    HalReturnToFirmware(HalQuickRebootRoutine);
}

DWORD __stdcall usbThread(void*) {
    usbh_core_init();
    usbh_xid_init();
    usbh_install_xid_conn_callback(onConnect, onDisconnect);
    for (;;) {
        usbh_pooling_hubs();
        if (resetAsked()) toDashboard();
        for (Slot& s : s_slots) {
            const u32 want = s.rumbleWant;
            xid_dev_t* dev = s.dev;
            if (dev && want != s.rumbleSet) {
                // the GameCube's motor is on or off
                if (usbh_xid_rumble(dev, want ? 0xA000 : 0, want ? 0x6000 : 0) == USBH_OK) s.rumbleSet = want;
            }
        }
        Sleep(10);
    }
}

#ifdef R2_XBOX_SERIAL
// Test builds: scripted presses from D:\input.txt, in the PC port's R2_INPUT form,
// "<vblank>:<BUTTON>[*frames],..." (input.cpp)
struct Press {
    u32 start, frames, button;
};
constexpr u32 kStickUp = 1u << 16, kStickDown = 1u << 17, kStickLeft = 1u << 18, kStickRight = 1u << 19;
constexpr u32 kTrigL = 1u << 20, kTrigR = 1u << 21;
std::vector<Press> s_script;
struct Poke {
    u32 start, frames, addr, value;
};
std::vector<Poke> s_pokes;  // W<address>=<value>, hex: a word of the game's memory held for a while; T: the frame's draws to the log (addr 0)
u32 s_tick = 0;

void loadScript() {
    FILE* f = fopen("D:\\input.txt", "rb");
    if (!f) return;
    std::string text(8192, '\0');
    text.resize(fread(text.data(), 1, text.size(), f));
    fclose(f);
    static const struct {
        const char* name;
        u32 bit;
    } names[] = {{"LEFT", 0x0001},      {"RIGHT", 0x0002},     {"DOWN", 0x0004},      {"UP", 0x0008},
                 {"Z", 0x0010},         {"R", 0x0020},         {"L", 0x0040},         {"A", 0x0100},
                 {"B", 0x0200},         {"X", 0x0400},         {"Y", 0x0800},         {"START", 0x1000},
                 {"SUP", kStickUp},     {"SDOWN", kStickDown}, {"SLEFT", kStickLeft}, {"SRIGHT", kStickRight},
                 {"LT", kTrigL},        {"RT", kTrigR}};
    const char* s = text.c_str();
    while (*s) {
        char* end;
        const u32 start = strtoul(s, &end, 10);
        if (*end != ':') break;
        s = end + 1;
        std::string name;
        while (*s && *s != '*' && *s != ',' && *s > ' ') name += *s++;
        u32 frames = 6;
        if (*s == '*') frames = strtoul(s + 1, &end, 10), s = end;
        if (name[0] == 'W' && name.size() > 10) {
            s_pokes.push_back({start, frames, u32(strtoul(name.c_str() + 1, nullptr, 16)), u32(strtoul(name.c_str() + 10, nullptr, 16))});
        }
        if (name == "RESET") s_pokes.push_back({start, 1, 1, 0});
        if (name == "T") s_pokes.push_back({start, 1, 0, 0});
        for (auto& n : names)
            if (name == n.name) s_script.push_back({start, frames, n.bit});
        while (*s && (*s == ',' || *s <= ' ')) s++;
    }
    logf("input", "%u scripted presses", unsigned(s_script.size()));
}

void applyScript(PadState& p) {
    s_tick = xbox::g_benchFrames && xbox::g_benchFrame >= 0 ? 100000 + 2 * u32(xbox::g_benchFrame) : s_tick + 1;  // (by the game's frames)
    for (const Poke& e : s_pokes)
        if (s_tick >= e.start && s_tick < e.start + e.frames) {
            if (e.addr == 1) s_resetTest = true;
            else if (e.addr) wr32(e.addr, e.value);
            else xbox::g_traceFrame = true;
        }
    u32 down = 0;
    for (const Press& e : s_script)
        if (s_tick >= e.start && s_tick < e.start + e.frames) down |= e.button;
    if (!down) return;
    p.connected = true;
    p.buttons |= u16(down & 0x1F7F);
    if (down & kStickUp) p.stickY = 255;
    if (down & kStickDown) p.stickY = 1;
    if (down & kStickLeft) p.stickX = 1;
    if (down & kStickRight) p.stickX = 255;
    if (down & kTrigL) p.triggerL = 170;
    if (down & kTrigR) p.triggerR = 170;
}
#endif

// A stick with a round deadzone, its travel past it spread over the GameCube stick's; the game
// clamps to the GameCube gate itself (PADClamp).
void stick(s16 x, s16 y, u8& outX, u8& outY) {
    constexpr float kDead = 7000.f, kFull = 31000.f;
    const float fx = x, fy = y, r = sqrtf(fx * fx + fy * fy);
    if (r <= kDead) {
        outX = outY = 0x80;
        return;
    }
    const float k = std::min(1.f, (r - kDead) / (kFull - kDead)) * 127.f / r;
    outX = u8(128 + int(fx * k));
    outY = u8(128 + int(fy * k));
}

// Analog travel to the value the game's PADClamp reads (30 to 170: input.cpp curveTrigger)
constexpr int kTrigRest = 12, kTrigClick = 240;
u8 trigger(int v, bool& click) {
    click = v >= kTrigClick;
    if (v <= kTrigRest) return 0;
    if (click) return 180;
    return u8(30 + (v - kTrigRest) * 140 / (kTrigClick - kTrigRest));
}

}  // namespace

void init(bool) {
    HANDLE h = CreateThread(nullptr, 32 * 1024, usbThread, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
#ifdef R2_XBOX_SERIAL
    loadScript();
#endif
}

void poll() {
    for (int i = 0; i < 4; i++) {
        PadState p;
        const Slot& s = s_slots[i];
        p.connected = i == 0;  // (port 1 always has a controller: the game asks for one otherwise)
        if (s.dev && s.fresh) {
            u8 r[20];
            for (int k = 0; k < 20; k++) r[k] = s.raw[k];
            p.connected = true;
            const u8 d = r[2];
            u16 b = 0x0080;                 // PAD_USE_ORIGIN
            if (d & 0x01) b |= 0x0008;      // up
            if (d & 0x02) b |= 0x0004;      // down
            if (d & 0x04) b |= 0x0001;      // left
            if (d & 0x08) b |= 0x0002;      // right
            if (d & 0x10) b |= 0x1000;      // START
            constexpr u8 kPressed = 0x20;   // (the face buttons are pressure sensitive)
            if (r[4] > kPressed) b |= 0x0100;
            if (r[5] > kPressed) b |= 0x0200;
            if (r[6] > kPressed) b |= 0x0400;
            if (r[7] > kPressed) b |= 0x0800;
            if (r[8] > kPressed || r[9] > kPressed) b |= 0x0010;  // Black, White: Z
            bool click;
            p.triggerL = trigger(r[10], click);
            if (click) b |= 0x0040;
            p.triggerR = trigger(r[11], click);
            if (click) b |= 0x0020;
            p.buttons = b;
            const auto s16At = [&](int o) { return s16(u16(r[o]) | (u16(r[o + 1]) << 8)); };
            stick(s16At(12), s16At(14), p.stickX, p.stickY);
            stick(s16At(16), s16At(18), p.substickX, p.substickY);
        }
#ifdef R2_XBOX_SERIAL
        if (i == 0) applyScript(p);
#endif
        padState(i) = p;
    }
}

void rumble(int chan, u32 cmd) {
    if (chan >= 0 && chan < 4) s_slots[chan].rumbleWant = cmd == 1 ? 1 : 0;  // (2: stop hard)
}

}  // namespace rt::input
