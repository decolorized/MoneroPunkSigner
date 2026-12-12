// CPA1 PC side: randomness from the operating system (§10.2: "ПК - из ГСЧ ОС").
// Windows: BCryptGenRandom (system preferred RNG). macOS / iOS / BSD:
// arc4random_buf (kernel CSPRNG). Linux / Android: getrandom(2), with
// /dev/urandom as the fallback for old kernels.
//
// SPDX-License-Identifier: MIT
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#include "cpa1_pc.h"

#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#if defined(_MSC_VER)
#pragma comment(lib, "bcrypt.lib")
#endif
bool cpa1_os_random(void* out, size_t n) {
    uint8_t* p = (uint8_t*)out;
    while (n) {
        ULONG k = n > 0x10000000u ? 0x10000000u : (ULONG)n;
        if (BCryptGenRandom(NULL, p, k, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
        p += k; n -= k;
    }
    return true;
}
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <stdlib.h>
bool cpa1_os_random(void* out, size_t n) { arc4random_buf(out, n); return true; }
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
bool cpa1_os_random(void* out, size_t n) {
    uint8_t* p = (uint8_t*)out;
#if defined(__linux__) && defined(SYS_getrandom)
    while (n) {
        long r = syscall(SYS_getrandom, p, n, 0);
        if (r < 0) { if (errno == EINTR) continue; break; }
        p += r; n -= (size_t)r;
    }
    if (!n) return true;
#endif
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; close(fd); return false; }
        p += r; n -= (size_t)r;
    }
    close(fd);
    return true;
}
#endif
