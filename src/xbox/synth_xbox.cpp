// MusyX's MIDI controllers (decomp/src/Musyx/MidiCtrl.cpp): what moves in the world sets volume, panning and pitch of its
// voice fifty times a second, mostly to what they are already
#include "gen.h"
#include "guest_xbox.h"

namespace rt {

// fn_80023524 (control, midi, song, value)
void hle_MidiControl(Ctx& c) {
    enum { kVoice = 0x404, kDataEntry = 6, kDataEntryLow = 0x26, kDataIncrement = 0x60, kDataDecrement = 0x61 };
    const u32 control = c.r[3] & 0xFF, midi = c.r[4] & 0xFF, song = c.r[5] & 0xFF, value = c.r[6] & 0x7F;
    if (midi == 0xFF) return;
    if (song != 0xFF || midi >= 64 || control == kDataEntry || control == kDataEntryLow || control == kDataIncrement || control == kDataDecrement) return ORIG(MidiControl)(c);
    u8& now = g_base[0x8008A0F0 + 134 * midi + control];  // sSoundControls
    if (now == value) return;
    now = u8(value);
    const u32 voice = get32(0x80096498) + kVoice * midi;  // (without a song "midi" is the voice's own number: SynthStart)
    if (midi >= get8(0x80075CF0 + 0x210) || get16(voice + 0x121) != (midi << 8 | 0xFF)) return;
    put32(voice + 0x214, 0x1FFF);  // mMidiDirty
    call(c, 0x8000FFC0, voice);     // SynthKeyChanged
}

}  // namespace rt
