#include <stddef.h>
#include <stdint.h>

/* Unified L1 AOT / starshell_gate syscall dispatch slot (HSL1 gate or HSL2 UML RPC). */
typedef long (*starshell_svc_dispatch_fn)(long nr, long a0, long a1, long a2,
                                          long a3, long a4, long a5);

__attribute__((visibility("default")))
starshell_svc_dispatch_fn g_svc_dispatch = NULL;

__attribute__((visibility("default")))
void ss_set_svc_dispatch(starshell_svc_dispatch_fn fn) {
    __atomic_store_n(&g_svc_dispatch, fn, __ATOMIC_RELEASE);
}

__attribute__((visibility("default")))
long ss_svc_call(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    starshell_svc_dispatch_fn fn = __atomic_load_n(&g_svc_dispatch, __ATOMIC_ACQUIRE);
    if (!fn) {
        return -38; /* -ENOSYS */
    }
    return fn(nr, a0, a1, a2, a3, a4, a5);
}

__attribute__((visibility("default")))
uint32_t ss_probe_magic(uint32_t x) {
    return (x ^ x) + 0x53544152u;
}

__attribute__((visibility("default")))
uint64_t ss_aot_prime_sum(uint32_t limit) {
    uint64_t count = 0;
    uint32_t sum = 0;
    for (uint32_t n = 2; n <= limit; n++) {
        uint32_t is_prime = 1;
        for (uint32_t d = 2; d * d <= n; d++) {
            if ((n % d) == 0) {
                is_prime = 0;
                break;
            }
        }
        if (is_prime) {
            count++;
            sum += n;
        }
    }
    return (count << 32) | (uint64_t)sum;
}

__attribute__((visibility("default")))
uint32_t ss_aot_adler32(uint32_t adler, const uint8_t *buf, uint32_t len) {
    uint32_t s1 = adler & 0xffffu;
    uint32_t s2 = (adler >> 16) & 0xffffu;
    for (uint32_t i = 0; i < len; i++) {
        s1 = (s1 + buf[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}
