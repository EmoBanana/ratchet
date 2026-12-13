/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * motor_sock.c - talk to the separate `ratchet-motor` drive process over a
 * Unix stream socket ("SET <speed> <force>\n" -> "OK <speed> <pos> <trips>\n").
 * If the drive is unreachable the gate keeps running and retries; the
 * drive's own watchdog keeps it stopped meanwhile.
 */
#include "ratchet/motor.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* macOS: ratchetd ignores SIGPIPE anyway */
#endif

typedef struct { int fd; char path[108]; uint64_t retry_ns; } sockm_t;

static int sock_connect(sockm_t *s)
{
    struct sockaddr_un sa;
    struct timeval tv = {0, 20000}; /* 20 ms: never stall the tick for long */
    s->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s->fd < 0) return -1;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, s->path, sizeof sa.sun_path - 1);
    if (connect(s->fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(s->fd); s->fd = -1; return -1; }
    setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return 0;
}

static int sock_set(void *impl, uint32_t speed, uint32_t force, uint64_t now_ns, rt_motor_state_t *st)
{
    sockm_t *s = impl;
    char buf[128];
    int len;
    ssize_t got = 0;
    if (st) st->ok = 0;
    if (s->fd < 0) {
        if (now_ns < s->retry_ns) return -1;
        s->retry_ns = now_ns + 500000000ull;
        if (sock_connect(s)) return -1;
    }
    len = snprintf(buf, sizeof buf, "SET %u %u\n", speed, force);
    if (send(s->fd, buf, (size_t)len, MSG_NOSIGNAL) != len) goto broken;
    while ((size_t)got < sizeof buf - 1) {
        ssize_t r = recv(s->fd, buf + got, sizeof buf - 1 - (size_t)got, 0);
        if (r <= 0) goto broken;
        got += r;
        if (memchr(buf, '\n', (size_t)got)) break;
    }
    buf[got] = 0;
    if (st) {
        unsigned long long trips = 0;
        if (sscanf(buf, "OK %lf %lf %llu", &st->speed, &st->pos_mm, &trips) == 3) { st->trips = trips; st->ok = 1; }
    }
    return 0;
broken:
    close(s->fd);
    s->fd = -1;
    return -1;
}

static void sock_close(void *impl)
{
    sockm_t *s = impl;
    if (s->fd >= 0) close(s->fd);
    free(s);
}

int rt_motor_open_sock(rt_motor_if_t *mi, const char *path)
{
    sockm_t *s = calloc(1, sizeof *s);
    if (!s) return -1;
    s->fd = -1;
    snprintf(s->path, sizeof s->path, "%s", path);
    sock_connect(s);
    mi->impl = s;
    mi->set = sock_set;
    mi->close = sock_close;
    return 0;
}
