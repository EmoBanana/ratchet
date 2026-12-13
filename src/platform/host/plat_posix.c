/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * plat_posix.c - time and randomness. POSIX only, so the same file builds
 * on Linux, macOS and QNX (QNX 8 has clock_gettime and /dev/random).
 */
#include "ratchet/gate.h"

#include <fcntl.h>
#include <time.h>
#include <unistd.h>

uint64_t rt_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int64_t rt_unix_time(void)
{
    return (int64_t)time(NULL);
}

int rt_random(uint8_t *buf, size_t n)
{
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd < 0) fd = open("/dev/random", O_RDONLY);
    if (fd < 0) return -1;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r <= 0) { close(fd); return -1; }
        got += (size_t)r;
    }
    close(fd);
    return 0;
}
