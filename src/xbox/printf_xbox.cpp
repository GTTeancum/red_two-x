// The printf family with floating point: nxdk's C library (PDCLib) skips %f, %e and %g, and the
// arguments after one are then read misaligned (a %s after a %f crashed in strlen). These
// definitions take the place of the library's (an object's symbols win over a library's), with
// stb_sprintf (public domain, src/xbox/third_party) doing the formatting.
#include <cstdarg>
#include <cstdio>
#include <cstring>

#define STB_SPRINTF_IMPLEMENTATION
#define STB_SPRINTF_STATIC
#include "third_party/stb_sprintf.h"

extern "C" {

int vsnprintf(char* buf, size_t n, const char* fmt, va_list ap) { return stbsp_vsnprintf(buf, int(n), fmt, ap); }
int snprintf(char* buf, size_t n, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int r = stbsp_vsnprintf(buf, int(n), fmt, ap);
    va_end(ap);
    return r;
}
int vsprintf(char* buf, const char* fmt, va_list ap) { return stbsp_vsprintf(buf, fmt, ap); }
int sprintf(char* buf, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int r = stbsp_vsprintf(buf, fmt, ap);
    va_end(ap);
    return r;
}
int vfprintf(FILE* f, const char* fmt, va_list ap) {
    char buf[2048];
    const int r = stbsp_vsnprintf(buf, sizeof buf, fmt, ap);
    if (r > 0) fwrite(buf, 1, size_t(r) < sizeof buf ? size_t(r) : sizeof buf - 1, f);
    return r;
}
int fprintf(FILE* f, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int r = vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}
int vprintf(const char* fmt, va_list ap) { return vfprintf(stdout, fmt, ap); }
int printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int r = vfprintf(stdout, fmt, ap);
    va_end(ap);
    return r;
}

}  // extern "C"
