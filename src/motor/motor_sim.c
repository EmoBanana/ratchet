/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * motor_sim.c - first-order drive model with a watchdog.
 */
#include "ratchet/motor.h"

#include <stdlib.h>
#include <string.h>

void rt_motor_sim_init(rt_motor_sim_t *m, uint32_t watchdog_ms)
{
    memset(m, 0, sizeof *m);
    m->tau_s = 0.08;
    m->brake = 5000;
    m->watchdog_ms = watchdog_ms ? watchdog_ms : 200;
}

void rt_motor_sim_set(rt_motor_sim_t *m, uint32_t speed, uint32_t force, uint64_t now_ns)
{
    m->setpoint = speed;
    m->force = force;
    m->last_set_ns = now_ns;
    m->tripped = 0;
}

void rt_motor_sim_step(rt_motor_sim_t *m, uint64_t now_ns)
{
    double dt;
    if (!m->last_step_ns) { m->last_step_ns = now_ns; return; }
    dt = (double)(now_ns - m->last_step_ns) / 1e9;
    m->last_step_ns = now_ns;
    if (dt <= 0) return;
    if (dt > 0.2) dt = 0.2;

    if (!m->last_set_ns || now_ns - m->last_set_ns > (uint64_t)m->watchdog_ms * 1000000ull) {
        /* nobody is commanding us: brake to a stop */
        if (!m->tripped && m->speed > 0) m->trips++;
        m->tripped = 1;
        m->speed -= m->brake * dt;
        if (m->speed < 0) m->speed = 0;
        m->force = 0;
    } else {
        double a = dt / (m->tau_s + dt);
        m->speed += (m->setpoint - m->speed) * a;
        if (m->speed < 0.5 && m->setpoint == 0) m->speed = 0;
    }
    m->pos_mm += m->speed * dt;
}

/* ---- in-process implementation of the driver interface ---- */

static int inproc_set(void *impl, uint32_t speed, uint32_t force, uint64_t now_ns, rt_motor_state_t *st)
{
    rt_motor_sim_t *m = impl;
    rt_motor_sim_step(m, now_ns);
    rt_motor_sim_set(m, speed, force, now_ns);
    if (st) { st->speed = m->speed; st->pos_mm = m->pos_mm; st->trips = m->trips; st->ok = 1; }
    return 0;
}

static void inproc_close(void *impl) { free(impl); }

int rt_motor_open_inproc(rt_motor_if_t *mi, uint32_t watchdog_ms)
{
    rt_motor_sim_t *m = malloc(sizeof *m);
    if (!m) return -1;
    rt_motor_sim_init(m, watchdog_ms);
    mi->impl = m;
    mi->set = inproc_set;
    mi->close = inproc_close;
    return 0;
}
