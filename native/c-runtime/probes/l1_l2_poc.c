#define _GNU_SOURCE
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static uint64_t tci_prime_sum(uint32_t limit) {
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

static uint32_t tci_adler32(uint32_t adler, const uint8_t *buf, uint32_t len) {
    uint32_t s1 = adler & 0xffffu;
    uint32_t s2 = (adler >> 16) & 0xffffu;
    for (uint32_t i = 0; i < len; i++) {
        s1 = (s1 + buf[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

__attribute__((noinline))
static uint64_t l1_aot_prime_sum(uint32_t limit) {
    register uint64_t x0 __asm__("x0") = limit;
    __asm__ volatile("hlt #0x54f0" : "+r"(x0) : : "memory");
    return x0;
}

__attribute__((noinline))
static uint32_t l1_aot_adler32(uint32_t adler, const uint8_t *buf, uint32_t len) {
    register uint64_t x0 __asm__("x0") = adler;
    register uint64_t x1 __asm__("x1") = (uint64_t)(uintptr_t)buf;
    register uint64_t x2 __asm__("x2") = len;
    __asm__ volatile("hlt #0x54f1" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return (uint32_t)x0;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int main(void) {
    const uint32_t limit = 50000;
    const uint32_t buf_len = 65536;
    uint8_t *buf = (uint8_t *)malloc(buf_len);
    for (uint32_t i = 0; i < buf_len; i++) {
        buf[i] = (uint8_t)((i * 131u + 17u) & 0xffu);
    }

    uint64_t t0 = now_ns();
    uint64_t p_tci = tci_prime_sum(limit);
    uint64_t t1 = now_ns();

    uint64_t p_aot = l1_aot_prime_sum(limit);
    uint64_t t2 = now_ns();

    uint32_t a_tci = 1;
    uint64_t t3 = now_ns();
    for (int r = 0; r < 20; r++) {
        a_tci = tci_adler32(a_tci, buf, buf_len);
    }
    uint64_t t4 = now_ns();

    uint32_t a_aot = 1;
    uint64_t t5 = now_ns();
    for (int r = 0; r < 20; r++) {
        a_aot = l1_aot_adler32(a_aot, buf, buf_len);
    }
    uint64_t t6 = now_ns();

    double p_tci_ms = (double)(t1 - t0) / 1e6;
    double p_aot_ms = (double)(t2 - t1) / 1e6;
    double a_tci_ms = (double)(t4 - t3) / 1e6;
    double a_aot_ms = (double)(t6 - t5) / 1e6;

    printf("L1_L2_POC prime_sum(%u): tci=0x%" PRIx64 " (%.3f ms) aot=0x%" PRIx64 " (%.3f ms) match=%d speedup=%.1fx\n",
           limit, p_tci, p_tci_ms, p_aot, p_aot_ms, p_tci == p_aot,
           p_aot_ms > 0.001 ? p_tci_ms / p_aot_ms : 0.0);
    printf("L1_L2_POC adler32(20x%uB, buf=%p): tci=0x%08x (%.3f ms) aot=0x%08x (%.3f ms) match=%d speedup=%.1fx\n",
           buf_len, (void *)buf, a_tci, a_tci_ms, a_aot, a_aot_ms, a_tci == a_aot,
           a_aot_ms > 0.001 ? a_tci_ms / a_aot_ms : 0.0);
    free(buf);
    return (p_tci == p_aot && a_tci == a_aot) ? 0 : 1;
}
