// Text on the picture that is on the screen right now, whoever drew it: for a console that has got stuck.
// It asks nothing of the kernel, the GPU, the C library's heap or the log, so it also works from an
// interrupt and with the disk locked: it finds the picture in the video chip and writes pixels.
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#include "platform_xbox.h"
#include "runtime.h"

namespace rt::xbox {
// (font_unscii_16.h is the inside of an array)
static const unsigned char kFont[] = {
#include <hal/font_unscii_16.h>
};

constexpr int kLeft = 40, kTop = 32, kColumns = 70;  // (a TV hides the edges)

void screenText(int row, const char* text, u32 color) {
    row %= kScreenRows;
    const u32 start = *reinterpret_cast<volatile u32*>(0xFD600800u) & 0x07FFFFFCu;  // PCRTC_START
    if (!start) return;
    // the GPU's own window on the memory: not cached, and right for tiled buffers too
    // (not static: setting that up needs the thread's own storage, which an interrupt may not have)
    const u32 window = MmIsAddressValid(reinterpret_cast<void*>(0xF0000000u)) ? 0xF0000000u : 0x80000000u;
    auto* line = reinterpret_cast<volatile u32*>(window | start) + (kTop + row * 16) * 640 + kLeft;
    for (int c = 0; c < kColumns; c++) {
        unsigned char ch = ' ';
        if (*text && *text != '\n') ch = static_cast<unsigned char>(*text++);
        const unsigned char* glyph = kFont + ch * 16;
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 8; x++) line[y * 640 + c * 8 + x] = glyph[y] & (0x80 >> x) ? color : 0xFF000000u;
    }
    if (window == 0x80000000u) __asm__ volatile("wbinvd" : : : "memory");
    else __asm__ volatile("sfence" : : : "memory");
}
}  // namespace rt::xbox
