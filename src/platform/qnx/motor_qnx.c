/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * motor_qnx.c - ratchetd's link to the drive on QNX: one devctl() per tick
 * to /dev/motor0 (a separate process; see motor_resmgr.c). If the drive
 * process is gone, the gate keeps running and reopens it.
 * Built only for QNX; not compiled in the development container.
 */
#ifdef __QNX__
#include "ratchet/motor.h"
#include "ratchet/qnx_motor_msg.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { int fd; char path[128]; uint64_t retry_ns; } qm_t;

static int qm_set(void *impl, uint32_t speed, uint32_t force, uint64_t now_ns, rt_motor_state_t *st)
{
    qm_t *q = impl;
    rt_motor_msg_t m;
    int r;
    if (st) st->ok = 0;
    if (q->fd < 0) {
        if (now_ns < q->retry_ns) return -1;
        q->retry_ns = now_ns + 500000000ull;
        q->fd = open(q->path, O_RDWR);
        if (q->fd < 0) return -1;
    }
    memset(&m, 0, sizeof m);
    m.speed = speed;
    m.force = force;
    r = devctl(q->fd, DCMD_RT_MOTOR_SET, &m, sizeof m, NULL);
    if (r != EOK) { close(q->fd); q->fd = -1; return -1; }
    if (st) { st->speed = m.meas_speed; st->pos_mm = m.pos_mm; st->trips = m.trips; st->ok = 1; }
    return 0;
}

static void qm_close(void *impl)
{
    qm_t *q = impl;
    if (q->fd >= 0) close(q->fd);
    free(q);
}

int rt_motor_open_qnx(rt_motor_if_t *mi, const char *path)
{
    qm_t *q = calloc(1, sizeof *q);
    if (!q) return -1;
    snprintf(q->path, sizeof q->path, "%s", path);
    q->fd = open(q->path, O_RDWR);
    if (q->fd < 0) fprintf(stderr, "ratchetd: %s not there yet (%s); will keep trying\n", path, strerror(errno));
    mi->impl = q;
    mi->set = qm_set;
    mi->close = qm_close;
    return 0;
}
#endif
