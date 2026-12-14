// Shims for the host clang's LLVM profile runtime, linked only into PS4_PGO=generate builds (ps4/CMakeLists.txt).
// The runtime in libclang_rt.profile-x86_64.a was built against glibc: its stdio and memcpy calls go through the
// fortified __*_chk entry points, and it asks prctl for a thread name. The kit's musl-derived libc has neither.
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *__memcpy_chk(void *dest, const void *src, size_t n, size_t destlen) {
    (void)destlen;
    return memcpy(dest, src, n);
}

void __stack_chk_fail(void) { abort(); }  // (the app itself is built without the stack protector)

int __vfprintf_chk(FILE *f, int flag, const char *fmt, va_list ap) {
    (void)flag;
    return vfprintf(f, fmt, ap);
}

int __vsnprintf_chk(char *s, size_t n, int flag, size_t slen, const char *fmt, va_list ap) {
    (void)flag, (void)slen;
    return vsnprintf(s, n, fmt, ap);
}

// weak: a libc that does have it keeps its own
__attribute__((weak)) int prctl(int option, ...) {
    (void)option;
    return -1;
}
