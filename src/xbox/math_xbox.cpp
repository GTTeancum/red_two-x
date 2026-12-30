// Math functions nxdk's C library leaves unimplemented (they assert): rounding to an integer.
// (and faster ones for what it does with bit fiddling: the x87 rounds to the nearest by itself,
// and changing its mode for the others is slow)
#include <cmath>

extern "C" {

double nearbyint(double x) {
    __asm__("frndint" : "+t"(x));
    return x;
}
double rint(double x) { return nearbyint(x); }
double trunc(double x) {
    const double r = nearbyint(x), d = x - r;
    return x >= 0 ? (d < 0 ? r - 1.0 : r) : (d > 0 ? r + 1.0 : r);
}
double floor(double x) {
    const double r = nearbyint(x);
    return r > x ? r - 1.0 : r;
}
double ceil(double x) {
    const double r = nearbyint(x);
    return r < x ? r + 1.0 : r;
}
float truncf(float x) { return float(trunc(double(x))); }
float floorf(float x) { return float(floor(double(x))); }
float ceilf(float x) { return float(ceil(double(x))); }

long lround(double x) {
    long r;
    __asm__("fistl %0" : "=m"(r) : "t"(x));
    const double d = x - double(r);  // halves went to the even one: away from zero they go
    return r + (d == 0.5 && x > 0 ? 1 : d == -0.5 && x < 0 ? -1 : 0);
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
