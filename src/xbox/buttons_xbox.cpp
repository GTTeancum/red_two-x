// The Xbox controller's buttons, and the console's own words, in the game's texts and pictures. The disc image
// stays as it is: the pictures (buttons_art.h, drawn by tools/xbox_buttons.py) take the places of the game's when those are
// made into textures, the texts when the game has loaded its own. The legal screens stay as they are.
//
// All there is on the disc: four 32x32 icons (A, B, X, Y: the front end's, the briefing room's and the hangars' copies are the
// same), the bar below the craft in the hangar with an X and a C-stick in it, the memory card shown while the game saves, and
// the texts below. (Two texts about the ion cannon say "the B button": that is B here, too.)
#include "buttons_xbox.h"

#include <cstring>

#include "buttons_art.h"
#include "platform_xbox.h"
#include "runtime.h"
#include "table.h"

namespace rt {
namespace {
struct Words {
    const char *name, *text;  // never longer than the game's
};
constexpr Words kWords[] = {
    {"ErrorMessages/DVD_Fatal", "An error has occurred.\r\nPlease turn the console off\r\nand on again."},
    {"ErrorMessages/DVD_Retry", "The disc image could not\r\nbe read. Please check\r\nthe file on the hard disk."},
    {"ErrorMessages/DVD_NoDisk", "The disc image\r\nis not there."},
    {"ErrorMessages/MemCard_AskFormat", "Erase saved games"},
    {"ErrorMessages/MemCard_AskManage", "Manage saved games"},
    {"ErrorMessages/MemCard_AskOriginal", "Look for saved games"},
    {"ErrorMessages/MemCard_AskOverwrite", "Overwrite saved games"},
    {"ErrorMessages/MemCard_Corrupt", "The saved games\r\nare damaged and need\r\nto be erased."},
    {"ErrorMessages/MemCard_Exist", "The hard disk has different\r\nStar Wars: Rogue Leader\r\nsaved games."},
    {"ErrorMessages/MemCard_Foreign", "The saved games are\r\nfrom a different territory."},
    {"ErrorMessages/MemCard_Format", "The saved games\r\nneed to be erased."},
    {"ErrorMessages/MemCard_Incompatible", "The saved games cannot\r\nbe used with this game."},
    {"ErrorMessages/MemCard_NoCard", "No place for\r\nsaved games."},
    {"ErrorMessages/MemCard_NoSpace", "Not enough free space\r\nfor saved games."},
    {"ErrorMessages/MemCard_SlotA", "Saved games:"},
    {"ErrorMessages/MemCard_SlotB", "Saved games 2:"},
    {"FrntEnd/loadGame/cardFull", "DISK FULL"},
    {"FrntEnd/loadGame/cardNeedsFormat", "SAVES ARE DAMAGED"},
    {"FrntEnd/loadGame/cardUnsupported", "SAVES UNREADABLE"},
    {"FrntEnd/loadGame/noMemoryCard", "CANNOT SAVE"},
};

struct Picture {
    u32 fmt, w, h, words, sum;  // the game's: format, size and what sumOf says
    const u32* art;             // nullptr: kArtBar's blocks over it
};
constexpr Picture kPictures[] = {
    {6, 32, 32, 1024, 0x1B76DD23, kArtButtonA}, {6, 32, 32, 1024, 0xE1B05408, kArtButtonB}, {6, 32, 32, 1024, 0xAB58990B, kArtButtonX},
    {6, 32, 32, 1024, 0xA1937B39, kArtButtonY}, {1, 48, 32, 384, 0xBBED13AD, kArtDisk},     {1, 48, 32, 384, 0x4881003B, kArtDisk},
    {14, 608, 48, 3648, 0x3A9F7E6D, nullptr},
};
}  // namespace

const u8* buttonsPicture(u32 fmt, u32 w, u32 h, const u8* src) {
    u32 sum = 0;
    for (const Picture& p : kPictures) {
        if (p.fmt != fmt || p.w != w || p.h != h) continue;
        const u32* s = reinterpret_cast<const u32*>(src);
        if (!sum) {
            sum = 0x811C9DC5;
            for (u32 i = 0; i < p.words; i++) sum = (sum ^ s[i]) * 0x01000193;
        }
        if (sum != p.sum) continue;
        if (p.art) return reinterpret_cast<const u8*>(p.art);
        static u32 bar[3648];
        memcpy(bar, src, sizeof bar);
        for (const ArtBlock& b : kArtBar) bar[2 * b.at] = b.a, bar[2 * b.at + 1] = b.b;
        return reinterpret_cast<const u8*>(bar);
    }
    return src;
}

// The game's texts are there: each has its name at +0, its length at +8C and its UTF-16 at +94
void hle_TextLoaded(Ctx& c) {
    ORIG(TextLoaded)(c);
    constexpr u32 kText = 0x7FE1CB00;
    const u32 count = rd32(kText + 0x0C), entries = rd32(kText + 0x10);
    u32 done = 0;
    for (u32 i = 0; i < count; i++) {
        const u32 e = rd32(entries + 4 * i);
        for (const Words& w : kWords) {
            u32 k = 0;
            while (w.name[k] && u8(w.name[k]) == rd8(e + k)) k++;
            if (w.name[k] || rd8(e + k)) continue;
            const u32 n = u32(strlen(w.text));
            if (n > rd16(e + 0x8C)) {
                logf("text", "no room for %s", w.name);
                break;
            }
            for (k = 0; k <= n; k++) wr16(e + 0x94 + 2 * k, u8(w.text[k]));
            wr16(e + 0x8C, n);
            done++;
            break;
        }
    }
    if (done != std::size(kWords)) logf("text", "%u of %u texts changed", done, u32(std::size(kWords)));
}

}  // namespace rt
