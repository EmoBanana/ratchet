/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * server.h - the gate daemon's main loop. One implementation per platform:
 *   src/platform/host/server_host.c : Unix socket + poll()   (Linux/macOS demo)
 *   src/platform/qnx/server_qnx.c   : resource manager /dev/ratchet, timer
 *                                     pulse, SCHED_FIFO, procmgr abilities
 */
#ifndef RATCHET_SERVER_H
#define RATCHET_SERVER_H

#include "ratchet/gate.h"
#include "ratchet/motor.h"
#include "ratchet/proto.h"

typedef struct rt_server_cfg {
    const char *listen_path;  /* host: socket path; QNX: device path      */
    uint32_t    tick_hz;      /* control loop rate                        */
    int         priority;     /* QNX: SCHED_FIFO priority of the tick     */
    int         verbose;
    char *const *argv;        /* QNX: the gate's own command line, so HAM can restart it */
} rt_server_cfg_t;

/* Shared by both platforms: one control tick. */
static inline void rt_server_tick(rt_gate_t *g, rt_motor_if_t *mi, rt_world_t *w, uint64_t now)
{
    uint32_t sp = 0, f = 0;
    rt_motor_state_t st = {0, 0, 0, 0};
    rt_gate_tick(g, now, &sp, &f);
    if (mi->set(mi->impl, sp, f, now, &st) == 0 && st.ok) {
        w->motor_speed = st.speed;
        w->motor_pos_mm = st.pos_mm;
        w->motor_trips = st.trips;
        g->in.cur_speed = (uint32_t)(st.speed + 0.5);
    }
}

int rt_server_run(rt_gate_t *g, rt_motor_if_t *mi, const rt_server_cfg_t *cfg);

#endif
