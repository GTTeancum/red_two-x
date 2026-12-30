// memcpy, memmove and memset for the original Xbox: nxdk's C library has byte-by-byte loops,
// and the runtime moves a lot of memory (DMA, the disc, textures). These take their place (an
// object's symbols win over a library's) with the Pentium III's string instructions.
#include <cstddef>
#include <cstdint>

extern "C" {

void* memcpy(void* dst, const void* src, size_t n) {
    void* d = dst;
    size_t words = n >> 2, rest = n & 3;
    __asm__ volatile("rep movsl\n\t"
                     "movl %3, %%ecx\n\t"
                     "rep movsb"
                     : "+D"(d), "+S"(src), "+c"(words)
                     : "r"(rest)
                     : "memory");
    return dst;
}

void* memmove(void* dst, const void* src, size_t n) {
    const uintptr_t d = uintptr_t(dst), s = uintptr_t(src);
    if (d - s >= n) return memcpy(dst, src, n);  // no overlap, or the destination is below
    // overlapping with the destination above: backwards
    void* de = static_cast<char*>(dst) + n - 1;
    const void* se = static_cast<const char*>(src) + n - 1;
    __asm__ volatile("std\n\t"
                     "rep movsb\n\t"
                     "cld"
                     : "+D"(de), "+S"(se), "+c"(n)
                     :
                     : "memory");
    return dst;
}

void* memset(void* dst, int c, size_t n) {
    void* d = dst;
    const uint32_t v = 0x01010101u * uint8_t(c);
    size_t words = n >> 2, rest = n & 3;
    __asm__ volatile("rep stosl\n\t"
                     "movl %3, %%ecx\n\t"
                     "rep stosb"
                     : "+D"(d), "+c"(words)
                     : "a"(v), "r"(rest)
                     : "memory");
    return dst;
}

}  // extern "C"
