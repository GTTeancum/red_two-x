// Sound on the original Xbox (audio.cpp's counterpart): first stage, no output.
#include "hw/musyx_dsp.h"
#include "runtime.h"

namespace rt::audio {
void init() {}
void push(const u8*, u32, u32) {}
void setGain(float) {}
void flush() {}
}  // namespace rt::audio
