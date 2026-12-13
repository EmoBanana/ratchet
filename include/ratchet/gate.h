/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * gate.h - the safety gate. It owns the loaded rules and turns each motor
 * command into a safe setpoint:
 *
 *   effective cap = min(factory max, every rule's cap)        (stacking)
 *   setpoint      = min(requested, effective cap), reached smoothly
 *                   (slow down, don't slam: a ramp limited by cap_accel)
 *
 * Adding a rule needs nothing but a passing verifier, because a verified
 * rule can only make the machine more careful. Removing one needs a
 * supervisor's signature over (machine, rule id, rule hash, fresh nonce).
 *
 * This file is platform-free: the QNX resource manager and the host demo
 * server both drive the same gate.
 */
#ifndef RATCHET_GATE_H
#define RATCHET_GATE_H

#include "ratchet/ctx.h"
#include "ratchet/isa.h"
#include "ratchet/verify.h"

#include <stdint.h>
#include <stddef.h>

#define RT_MAX_RULES     32
#define RT_MAX_EVENTS    32
#define RT_MAX_LOG       64
#define RT_HIST_BUCKETS  64   /* 0.25 us each: 0..16 us, last = overflow */
#define RT_SRC_MAX       1024

typedef enum { RT_ORIGIN_FACTORY = 0, RT_ORIGIN_SITE, RT_ORIGIN_AI, RT_ORIGIN_OPERATOR, RT_ORIGIN_COUNT } rt_origin_t;
const char *rt_origin_name(rt_origin_t o);
int         rt_origin_parse(const char *s, rt_origin_t *o);

typedef struct rt_rule {
    int         used;
    uint32_t    id;
    rt_origin_t origin;
    char        author[32];
    char        name[64];
    char        src[RT_SRC_MAX];  /* rule-language text if known, for review */
    rt_insn_t  *code;
    size_t      n;
    uint8_t     hash[32];
    uint32_t    wcet_insns;
    uint32_t    caps_mask;
    int64_t     loaded_unix;
    /* what it has cost so far */
    uint64_t    binding_ms[RT_NUM_CAPS]; /* time it was the strictest rule  */
    double      lost_mm;                 /* distance not travelled because of it */
    uint64_t    faults;
    uint64_t    last_reason;
} rt_rule_t;

typedef struct rt_event {
    int64_t  unix_time;
    uint32_t person_mm;
    uint32_t speed;
    int32_t  binding_rule;
    uint32_t seq;
} rt_event_t;

typedef struct rt_decision {
    uint32_t req_speed, req_force;
    uint32_t cap[RT_NUM_CAPS];
    int32_t  binding[RT_NUM_CAPS];   /* rule id, or -1 = factory maximum */
    uint64_t reason[RT_NUM_CAPS];    /* the binding rule's r0 */
    uint32_t eval_ns;
    int      faulted;                /* a rule faulted: failed closed */
} rt_decision_t;

typedef struct rt_gate {
    rt_limits_t lim;
    char        machine_id[32];
    char        state_dir[256];
    uint8_t     supervisor_pk[32];
    int         have_pk;

    rt_rule_t   rules[RT_MAX_RULES];
    uint32_t    next_id;

    /* inputs (sensors) */
    ratchet_ctx_t in;
    uint64_t    last_sense_ns;
    /* command */
    uint64_t    last_cmd_ns;
    uint32_t    cmd_timeout_ms;   /* no command for this long: ask for 0  */
    uint32_t    sense_timeout_ms; /* no sensor update for this long: assume a person is close */
    /* output */
    double      out_speed;        /* smoothed setpoint, mm/s */
    uint32_t    out_force;
    uint32_t    decel_max;        /* braking ramp, mm/s^2 (factory) */
    uint64_t    last_tick_ns;
    rt_decision_t last;

    /* timing of the rule checks themselves */
    uint64_t    evals;
    uint64_t    eval_ns_sum;
    uint32_t    eval_ns_max;
    uint32_t    eval_ns_min;
    uint32_t    hist[RT_HIST_BUCKETS];

    /* near misses */
    rt_event_t  events[RT_MAX_EVENTS];
    uint32_t    event_seq;
    uint64_t    near_miss_until_ns;
    uint64_t    near_miss_times_ns[16];
    uint32_t    near_miss_mm;     /* person closer than this ... */
    uint32_t    near_miss_speed;  /* ... while faster than this = near miss */

    /* pending removal requests */
    struct { uint32_t rule_id; uint8_t nonce[16]; uint64_t expires_ns; int used; } pend[4];

    /* human-readable log ring (dashboard and `ratchetctl log`) */
    char        log[RT_MAX_LOG][160];
    uint32_t    log_seq;
} rt_gate_t;

/* time + randomness come from the platform layer */
uint64_t rt_now_ns(void);
int64_t  rt_unix_time(void);
int      rt_random(uint8_t *buf, size_t n);

int  rt_gate_init(rt_gate_t *g, const rt_limits_t *lim, const char *machine_id,
                  const char *state_dir, const uint8_t *supervisor_pk /* 32 bytes or NULL */);
void rt_gate_free(rt_gate_t *g);
void rt_gate_logf(rt_gate_t *g, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Verify and add a rule. On success *id_out is set and the rule is saved
 * to state_dir so it survives a restart. On rejection, rep says why. */
int  rt_gate_add(rt_gate_t *g, rt_origin_t origin, const char *author, const char *name,
                 const char *src, const rt_insn_t *code, size_t n,
                 uint32_t *id_out, rt_verify_report_t *rep);

/* Sensors and commands */
int  rt_gate_sense(rt_gate_t *g, const char *key, uint32_t value, uint64_t now_ns);
void rt_gate_command(rt_gate_t *g, uint32_t req_speed, uint32_t req_force, uint64_t now_ns);

/* Evaluate every rule for the current inputs (fills g->last). */
void rt_gate_eval(rt_gate_t *g, uint64_t now_ns, rt_decision_t *d);

/* One control tick: evaluate, ramp, detect near misses. Returns the
 * setpoint for the motor driver. Call at a fixed rate (e.g. 100 Hz) and
 * after every command. */
void rt_gate_tick(rt_gate_t *g, uint64_t now_ns, uint32_t *speed_out, uint32_t *force_out);

/* Removal with a signed approval */
int  rt_gate_remove_request(rt_gate_t *g, uint32_t id, uint64_t now_ns,
                            char *msg_out, size_t cap, char *nonce_hex_out);
int  rt_gate_remove(rt_gate_t *g, uint32_t id, const char *nonce_hex, const char *sig_hex,
                    uint64_t now_ns, char *err, size_t errcap);
/* The exact bytes a supervisor signs. */
int  rt_removal_message(char *out, size_t cap, const char *machine_id, uint32_t id,
                        const uint8_t hash[32], const uint8_t nonce[16]);

rt_rule_t *rt_gate_find(rt_gate_t *g, uint32_t id);
int        rt_gate_count(const rt_gate_t *g);
uint32_t   rt_gate_p99_ns(const rt_gate_t *g);

/* hex helpers */
void rt_hex(char *out, const uint8_t *in, size_t n);
int  rt_unhex(uint8_t *out, size_t n, const char *in);

#endif
