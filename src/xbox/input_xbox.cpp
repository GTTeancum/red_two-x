// Controllers on the original Xbox (input.cpp's counterpart): first stage, no pads.
#include "hw/gx_fifo.h"
#include "runtime.h"

namespace rt::input {
void init(bool) {}
void poll() {}
void rumble(int, u32) {}
}  // namespace rt::input
