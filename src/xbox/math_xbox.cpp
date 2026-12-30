// Math functions nxdk's C library leaves unimplemented (they assert): rounding to an integer.
#include <cmath>

extern "C" {

long lround(double x) {
    const double t = std::trunc(x);
    const double f = x - t;  // exact
    return long(t) + (f >= 0.5 ? 1 : f <= -0.5 ? -1 : 0);
}
long lroundf(float x) { return lround(double(x)); }
long long llround(double x) { return (long long)lround(x); }
long long llroundf(float x) { return (long long)lround(double(x)); }
long lrint(double x) {
    long r;
    __asm__("fistpl %0" : "=m"(r) : "t"(x) : "st");  // the current rounding mode (nearest)
    return r;
}
long lrintf(float x) { return lrint(double(x)); }

}  // extern "C"
