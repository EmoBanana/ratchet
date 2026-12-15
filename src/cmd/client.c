/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * client.c - send one request to the gate and read the whole answer.
 *   a path under /dev/ : QNX resource manager (open, write, read, close)
 *   anything else      : Unix stream socket (host demo)
 */
#include "client.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

volatile sig_atomic_t rt_client_timed_out;

static int write_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR && !rt_client_timed_out) continue; return -1; }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

int rt_client_request(const char *path, const char *req, char *out, size_t cap)
{
    int fd;
    size_t got = 0, rl = strlen(req);
    int is_dev = !strncmp(path, "/dev/", 5);
    char *line;

    if (cap == 0) return -1;
    out[0] = 0;
    if (is_dev) {
        fd = open(path, O_RDWR);
        if (fd < 0) { snprintf(out, cap, "ERR cannot open %s: %s\n", path, strerror(errno)); return -1; }
    } else {
        struct sockaddr_un sa;
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) { snprintf(out, cap, "ERR socket: %s\n", strerror(errno)); return -1; }
        memset(&sa, 0, sizeof sa);
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
            snprintf(out, cap, "ERR the gate is not reachable at %s (%s). Is ratchetd running?\n", path, strerror(errno));
            close(fd);
            return -1;
        }
    }
    line = malloc(rl + 2);
    if (!line) { close(fd); return -1; }
    memcpy(line, req, rl);
    line[rl] = '\n';
    line[rl + 1] = 0;
    /* QNX: the whole request must arrive in one write() so the resource
     * manager sees it in one message */
    if (write_all(fd, line, rl + 1)) { free(line); close(fd); snprintf(out, cap, "ERR write failed\n"); return -1; }
    free(line);
    for (;;) {
        ssize_t r = read(fd, out + got, cap - 1 - got);
        if (r < 0 && errno == EINTR && !rt_client_timed_out) continue;
        if (r <= 0) break;
        got += (size_t)r;
        if (got >= cap - 1) break;
    }
    out[got] = 0;
    close(fd);
    return got ? 0 : -1;
}
