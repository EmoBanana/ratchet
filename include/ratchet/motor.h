/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * motor.h - a simulated drive (excavator swing / robot joint) and the
 * small interface the gate uses to talk to a real or simulated driver.
 *
 * The simulated drive has its own watchdog: if the gate stops sending
 * setpoints for watchdog_ms it brakes to a stop on its own. So killing or
 * crashing the gate stops the machine; killing the AI changes nothing.
 */
#ifndef RATCHET_MOTOR_H
#define RATCHET_MOTOR_H

#include <stdint.h>

typedef struct rt_motor_sim {
    double   speed;        /* mm/s, measured */
    double   pos_mm;       /* distance travelled */
    double   setpoint;     /* last setpoint from the gate */
    uint32_t force;
    double   tau_s;        /* drive lag (first order) */
    double   brake;        /* watchdog braking, mm/s^2 */
    uint32_t watchdog_ms;
    uint64_t last_set_ns;
    uint64_t last_step_ns;
    int      tripped;      /* watchdog has fired since last setpoint */
    uint64_t trips;
} rt_motor_sim_t;

void   rt_motor_sim_init(rt_motor_sim_t *m, uint32_t watchdog_ms);
void   rt_motor_sim_set(rt_motor_sim_t *m, uint32_t speed, uint32_t force, uint64_t now_ns);
void   rt_motor_sim_step(rt_motor_sim_t *m, uint64_t now_ns);

/* What the gate reads back after each setpoint. */
typedef struct rt_motor_state {
    double   speed;      /* mm/s */
    double   pos_mm;
    uint64_t trips;      /* times the drive's own watchdog stopped it */
    int      ok;         /* 1 = the drive answered */
} rt_motor_state_t;

/* What the gate process uses to reach the drive.
 *   in-process : tests and the single-process demo
 *   socket     : host demo, drive is the separate `ratchet-motor` process
 *   QNX        : drive is a resource manager at /dev/motor0; set() is one
 *                devctl() = one MsgSend() round trip */
typedef struct rt_motor_if {
    void *impl;
    int  (*set)(void *impl, uint32_t speed, uint32_t force, uint64_t now_ns, rt_motor_state_t *st);
    void (*close)(void *impl);
} rt_motor_if_t;

int rt_motor_open_inproc(rt_motor_if_t *mi, uint32_t watchdog_ms);
int rt_motor_open_sock(rt_motor_if_t *mi, const char *path);
#ifdef __QNX__
int rt_motor_open_qnx(rt_motor_if_t *mi, const char *path);
#endif

#endif
