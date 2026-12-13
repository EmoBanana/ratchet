/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * ratchet-motor (host build) - the simulated drive as its own process, so
 * the demo can kill the gate and watch the drive stop by itself.
 *
 *   SET <speed> <force>   from the gate only (first connection to send SET
 *                         owns the drive until it disconnects)
 *   GET                   anyone: "OK <speed> <pos_mm> <trips> <setpoint>"
 *
 * On QNX the same simulation is served as /dev/motor0 by
 * src/platform/qnx/motor_resmgr.c and only the gate's user id may set it.
 */
#include "ratchet/gate.h"
#include "ratchet/motor.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define MAXC 8

static volatile sig_atomic_t stop_flag;
static void on_signal(int s) { (void)s; stop_flag = 1; }

int main(int argc, char **argv)
{
    const char *path = "/tmp/ratchet-motor.sock";
    uint32_t wd = 200;
    int k, lfd, owner = -1, fds[MAXC];
    char bufs[MAXC][256];
    size_t lens[MAXC];
    struct sockaddr_un sa;
    rt_motor_sim_t m;
    uint64_t last_print = 0;
    int quiet = 0;

    for (k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "--socket") && k + 1 < argc) path = argv[++k];
        else if (!strcmp(argv[k], "--watchdog-ms") && k + 1 < argc) wd = (uint32_t)atoi(argv[++k]);
        else if (!strcmp(argv[k], "--quiet")) quiet = 1;
        else { fprintf(stderr, "usage: ratchet-motor [--socket PATH] [--watchdog-ms N] [--quiet]\n"); return 2; }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    rt_motor_sim_init(&m, wd);

    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    unlink(path);
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(lfd, 8) < 0) { perror("ratchet-motor"); return 1; }
    chmod(path, 0600);
    for (k = 0; k < MAXC; k++) { fds[k] = -1; lens[k] = 0; }
    fprintf(stderr, "ratchet-motor: simulated drive on %s, watchdog %u ms\n", path, wd);

    while (!stop_flag) {
        struct pollfd pf[MAXC + 1];
        int map[MAXC + 1], np = 0, i;
        uint64_t now;
        pf[np].fd = lfd; pf[np].events = POLLIN; map[np++] = -1;
        for (k = 0; k < MAXC; k++) if (fds[k] >= 0) { pf[np].fd = fds[k]; pf[np].events = POLLIN; map[np++] = k; }
        poll(pf, (nfds_t)np, 10);
        now = rt_now_ns();
        rt_motor_sim_step(&m, now);
        for (i = 0; i < np; i++) {
            if (!pf[i].revents) continue;
            if (map[i] < 0) {
                int fd = accept(lfd, NULL, NULL);
                if (fd < 0) continue;
                for (k = 0; k < MAXC && fds[k] >= 0; k++) ;
                if (k == MAXC) { close(fd); continue; }
                fds[k] = fd; lens[k] = 0;
                continue;
            }
            k = map[i];
            {
                ssize_t r = read(fds[k], bufs[k] + lens[k], sizeof bufs[k] - 1 - lens[k]);
                char *nl;
                if (r <= 0) {
                    if (owner == k) { owner = -1; if (!quiet) fprintf(stderr, "ratchet-motor: gate disconnected; watchdog will stop the drive\n"); }
                    close(fds[k]); fds[k] = -1; continue;
                }
                lens[k] += (size_t)r;
                bufs[k][lens[k]] = 0;
                while ((nl = strchr(bufs[k], '\n'))) {
                    char reply[128];
                    unsigned sp, f;
                    *nl = 0;
                    if (sscanf(bufs[k], "SET %u %u", &sp, &f) == 2) {
                        if (owner < 0) { owner = k; if (!quiet) fprintf(stderr, "ratchet-motor: gate connected\n"); }
                        if (owner == k) rt_motor_sim_set(&m, sp, f, now);
                        else { snprintf(reply, sizeof reply, "ERR another process owns this drive\n"); goto send; }
                    }
                    snprintf(reply, sizeof reply, "OK %.1f %.0f %llu %.0f\n", m.speed, m.pos_mm, (unsigned long long)m.trips, m.setpoint);
                send:
                    if (write(fds[k], reply, strlen(reply)) < 0) { /* client gone; poll will notice */ }
                    lens[k] -= (size_t)(nl + 1 - bufs[k]);
                    memmove(bufs[k], nl + 1, lens[k] + 1);
                }
                if (lens[k] >= sizeof bufs[k] - 1) lens[k] = 0;
            }
        }
        if (!quiet && m.tripped && now - last_print > 1000000000ull && m.speed > 0) {
            fprintf(stderr, "ratchet-motor: WATCHDOG - no setpoint from the gate, braking (%.0f mm/s)\n", m.speed);
            last_print = now;
        }
    }
    unlink(path);
    return 0;
}
