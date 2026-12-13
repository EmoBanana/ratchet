/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 */
#include "ratchet/ctx.h"

#include <string.h>

/* Keep in step with ratchet_ctx_t in ctx.h (checked in tests). */
const rt_field_t rt_fields[] = {
    {"req_speed",       0, 0, "mm/s", "speed the operator or program asked for"},
    {"req_force",       4, 0, "N",    "force asked for"},
    {"cur_speed",       8, 0, "mm/s", "measured speed right now"},
    {"person_mm",      12, 0, "mm",   "distance to the nearest person (4294967295 = nobody seen)"},
    {"zone",           16, 0, "",     "work zone id"},
    {"load_kg",        20, 0, "kg",   "load being carried"},
    {"operator_level", 24, 0, "",     "0 trainee, 1 certified, 2 supervisor"},
    {"minute_of_day",  28, 0, "min",  "local time, 0..1439"},
    {"flags",          32, 0, "",     "bit 0 rain, bit 1 night, bit 2 e-stop test, bit 3 maintenance"},
    {"near_miss_count",36, 0, "",     "near misses logged in the last hour"},
    {"cap_speed",      64, 1, "mm/s", "maximum speed"},
    {"cap_force",      68, 1, "N",    "maximum force"},
    {"cap_accel",      72, 1, "mm/s^2","maximum acceleration"},
};
const size_t rt_num_fields = sizeof rt_fields / sizeof rt_fields[0];

const rt_field_t *rt_field_by_name(const char *name)
{
    size_t i;
    for (i = 0; i < rt_num_fields; i++)
        if (strcmp(rt_fields[i].name, name) == 0) return &rt_fields[i];
    /* short names for caps: speed, force, accel */
    if (strcmp(name, "speed") == 0) return rt_field_by_name("cap_speed");
    if (strcmp(name, "force") == 0) return rt_field_by_name("cap_force");
    if (strcmp(name, "accel") == 0) return rt_field_by_name("cap_accel");
    return NULL;
}

const rt_field_t *rt_field_by_offset(uint32_t off)
{
    size_t i;
    for (i = 0; i < rt_num_fields; i++)
        if (rt_fields[i].offset == off) return &rt_fields[i];
    return NULL;
}

void rt_limits_default(rt_limits_t *l)
{
    l->cap_max[RT_CAP_SPEED] = 2000;   /* 2 m/s  */
    l->cap_max[RT_CAP_FORCE] = 5000;   /* 5 kN   */
    l->cap_max[RT_CAP_ACCEL] = 3000;   /* 3 m/s^2 */
    l->cap_max[RT_CAP_RESERVED] = 0;   /* unused channel */
}
