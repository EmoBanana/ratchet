/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * ctx.h - the one block of memory a rule is allowed to touch.
 *
 * A rule program receives r1 = pointer to a ratchet_ctx_t.
 *   bytes  0..63  inputs  (read-only)  : the command being asked for and
 *                                        what the sensors see right now
 *   bytes 64..79  outputs (write-only*): caps. The gate fills each one with
 *                                        the machine's factory maximum before
 *                                        the rule runs; the rule may lower it.
 *   (*) a rule may also read an output back, e.g. to take a minimum.
 *
 * Every field is a little-endian uint32_t. Nothing else is reachable.
 */
#ifndef RATCHET_CTX_H
#define RATCHET_CTX_H

#include <stdint.h>
#include <stddef.h>

#define RT_NONE 0xFFFFFFFFu /* "no reading", e.g. nobody detected */

typedef struct ratchet_ctx {
    /* ---- inputs: read-only ------------------------------------------ */
    uint32_t req_speed;       /*  0 speed the operator/program asked for, mm/s   */
    uint32_t req_force;       /*  4 force asked for, newtons                     */
    uint32_t cur_speed;       /*  8 measured speed now, mm/s                     */
    uint32_t person_mm;       /* 12 nearest person, mm (RT_NONE = nobody seen)   */
    uint32_t zone;            /* 16 work zone id (site defined)                  */
    uint32_t load_kg;         /* 20 load being carried, kg                       */
    uint32_t operator_level;  /* 24 0 trainee, 1 certified, 2 supervisor         */
    uint32_t minute_of_day;   /* 28 0..1439, local time                          */
    uint32_t flags;           /* 32 RT_FLAG_* bits                               */
    uint32_t near_miss_count; /* 36 near misses logged in the last hour          */
    uint32_t reserved_in[6];  /* 40..63 reserved, read as 0                      */
    /* ---- outputs: caps (only ever lowered) ------------------------- */
    uint32_t cap_speed;       /* 64 max speed, mm/s                              */
    uint32_t cap_force;       /* 68 max force, N                                 */
    uint32_t cap_accel;       /* 72 max acceleration, mm/s^2                     */
    uint32_t cap_reserved;    /* 76 reserved cap channel                         */
} ratchet_ctx_t;

#define RT_CTX_SIZE        80u
#define RT_CTX_INPUT_END   64u  /* [0, 64) is input, read-only        */
#define RT_CTX_OUTPUT_BEGIN 64u /* [64, 80) is output caps            */
#define RT_NUM_CAPS        4u

enum { RT_CAP_SPEED = 0, RT_CAP_FORCE = 1, RT_CAP_ACCEL = 2, RT_CAP_RESERVED = 3 };

#define RT_FLAG_RAIN       (1u << 0)
#define RT_FLAG_NIGHT      (1u << 1)
#define RT_FLAG_ESTOP_TEST (1u << 2)
#define RT_FLAG_MAINT      (1u << 3)

/* Field table, shared by the rule compiler, the verifier and the tools. */
typedef struct rt_field {
    const char *name;
    uint32_t    offset;
    int         is_cap;   /* 1 = output cap, 0 = input */
    const char *unit;
    const char *help;
} rt_field_t;

extern const rt_field_t rt_fields[];
extern const size_t     rt_num_fields;
const rt_field_t *rt_field_by_name(const char *name);
const rt_field_t *rt_field_by_offset(uint32_t off);

/* The machine profile: the factory maximum for each cap channel. Rules can
 * never ask for more than this; the gate starts every evaluation here. */
typedef struct rt_limits {
    uint32_t cap_max[RT_NUM_CAPS];
} rt_limits_t;

void rt_limits_default(rt_limits_t *l);

#endif
