#pragma once
#include <stdint.h>
#include <unistd.h>
#ifdef __cplusplus
extern "C" {
#endif
int getentropy(void *buf, size_t len);
#ifdef __cplusplus
}
#endif
static inline uint32_t arc4random(void) {
    uint32_t v = 0;
    getentropy(&v, sizeof v);
    return v;
}
static inline uint32_t arc4random_uniform(uint32_t n) {
    if (n < 2) return 0;
    uint32_t min = -n % n, r;
    do r = arc4random(); while (r < min);
    return r % n;
}
