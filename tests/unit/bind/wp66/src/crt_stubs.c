/* WP-66 unit-test inputs (tests/unit/bind/wp66, built by build.ps1 with cl; not built by CMake): the CRT functions cl may call
   from /O2 code, for the images linked without a CRT. memmove is in the WP-57/WP-60 support objects. Compiled with /Oi- (an
   intrinsic function cannot be defined otherwise). */
typedef unsigned long long size_t_;
void* memcpy(void* d, const void* s, size_t_ n) {
    unsigned char* dd = (unsigned char*)d;
    const unsigned char* ss = (const unsigned char*)s;
    for (size_t_ i = 0; i < n; ++i) dd[i] = ss[i];
    return d;
}
void* memset(void* d, int v, size_t_ n) {
    unsigned char* dd = (unsigned char*)d;
    for (size_t_ i = 0; i < n; ++i) dd[i] = (unsigned char)v;
    return d;
}
int memcmp(const void* a, const void* b, size_t_ n) {
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    for (size_t_ i = 0; i < n; ++i) {
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    }
    return 0;
}
