/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * server_host.c - host stand-in for the QNX resource manager: a Unix
 * stream socket, one request per connection, and a fixed-rate tick.
 */
#include "ratchet/server.h"

#include <errno.h>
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

#define MAX_CLIENTS 16

typedef struct {
    int    fd;
    char  *in;
    size_t in_len;
    char  *out;
    size_t out_len, out_off;
    uint64_t opened_ns;
} client_t;

static volatile sig_atomic_t stop_flag;
static void on_signal(int s) { (void)s; stop_flag = 1; }

static void client_close(client_t *c)
{
    if (c->fd >= 0) close(c->fd);
    free(c->in);
    free(c->out);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

int rt_server_run(rt_gate_t *g, rt_motor_if_t *mi, const rt_server_cfg_t *cfg)
{
    struct sockaddr_un sa;
    int lfd, k;
    client_t cl[MAX_CLIENTS];
    rt_world_t w = {0, 0, 0, "host", cfg->tick_hz};
    uint64_t period = 1000000000ull / (cfg->tick_hz ? cfg->tick_hz : 100), next;
    rt_peer_t peer = {0, RT_ORIGIN_SITE};
    char *resp = malloc(RT_PROTO_MAX_RESP);

    if (!resp) return 1;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (strlen(cfg->listen_path) >= sizeof sa.sun_path) { fprintf(stderr, "socket path too long\n"); return 1; }
    strcpy(sa.sun_path, cfg->listen_path);
    unlink(cfg->listen_path);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) < 0) { perror("bind"); return 1; }
    chmod(cfg->listen_path, 0660);
    if (listen(lfd, 16) < 0) { perror("listen"); return 1; }
    fcntl(lfd, F_SETFL, O_NONBLOCK);
    for (k = 0; k < MAX_CLIENTS; k++) { memset(&cl[k], 0, sizeof cl[k]); cl[k].fd = -1; }

    fprintf(stderr, "ratchetd: %s listening on %s, tick %u Hz\n", g->machine_id, cfg->listen_path, w.tick_hz);
    next = rt_now_ns() + period;
    while (!stop_flag) {
        struct pollfd pf[MAX_CLIENTS + 1];
        int idx[MAX_CLIENTS + 1], np = 0, timeout_ms;
        uint64_t now = rt_now_ns();

        if (now >= next) {
            rt_server_tick(g, mi, &w, now);
            next += period;
            if (now > next + 10 * period) next = now + period; /* we were stopped: don't spin to catch up */
            continue;
        }
        timeout_ms = (int)((next - now) / 1000000ull);

        pf[np].fd = lfd; pf[np].events = POLLIN; idx[np++] = -1;
        for (k = 0; k < MAX_CLIENTS; k++) {
            if (cl[k].fd < 0) continue;
            if (now - cl[k].opened_ns > 2000000000ull) { client_close(&cl[k]); continue; } /* slow client */
            pf[np].fd = cl[k].fd;
            pf[np].events = cl[k].out ? POLLOUT : POLLIN;
            idx[np++] = k;
        }
        if (poll(pf, (nfds_t)np, timeout_ms) <= 0) continue;
        now = rt_now_ns();
        for (k = 0; k < np; k++) {
            client_t *c;
            if (!pf[k].revents) continue;
            if (idx[k] < 0) {
                int fd = accept(lfd, NULL, NULL), s;
                if (fd < 0) continue;
                for (s = 0; s < MAX_CLIENTS && cl[s].fd >= 0; s++) ;
                if (s == MAX_CLIENTS) { close(fd); continue; }
                fcntl(fd, F_SETFL, O_NONBLOCK);
                cl[s].fd = fd;
                cl[s].opened_ns = now;
                continue;
            }
            c = &cl[idx[k]];
            if (c->out) {
                ssize_t wr = write(c->fd, c->out + c->out_off, c->out_len - c->out_off);
                if (wr > 0) c->out_off += (size_t)wr;
                if (wr < 0 && errno != EAGAIN) { client_close(c); continue; }
                if (c->out_off >= c->out_len) client_close(c);
                continue;
            }
            {
                char buf[4096];
                ssize_t rd = read(c->fd, buf, sizeof buf);
                char *nl;
                if (rd <= 0) { client_close(c); continue; }
                if (c->in_len + (size_t)rd > RT_PROTO_MAX_REQ + 2) { client_close(c); continue; }
                c->in = realloc(c->in, c->in_len + (size_t)rd + 1);
                if (!c->in) { client_close(c); continue; }
                memcpy(c->in + c->in_len, buf, (size_t)rd);
                c->in_len += (size_t)rd;
                c->in[c->in_len] = 0;
                nl = strchr(c->in, '\n');
                if (!nl) continue;
                *nl = 0;
                c->out_len = rt_proto_handle(g, &w, &peer, c->in, resp, RT_PROTO_MAX_RESP, now);
                c->out = malloc(c->out_len ? c->out_len : 1);
                if (!c->out) { client_close(c); continue; }
                memcpy(c->out, resp, c->out_len);
                c->out_off = 0;
                if (cfg->verbose) fprintf(stderr, "> %.60s\n", c->in);
                /* a command should take effect now, not at the next tick */
                if (!strncmp(c->in, "CMD", 3)) rt_server_tick(g, mi, &w, now);
            }
        }
    }
    fprintf(stderr, "ratchetd: stopping; the drive's watchdog brings it to a stop\n");
    for (k = 0; k < MAX_CLIENTS; k++) if (cl[k].fd >= 0) client_close(&cl[k]);
    close(lfd);
    unlink(cfg->listen_path);
    free(resp);
    return 0;
}
