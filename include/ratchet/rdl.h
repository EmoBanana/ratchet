/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * rdl.h - the Ratchet rule language. A tiny language that people and the
 * AI write; it compiles to rule bytecode. The compiler is NOT trusted:
 * whatever it produces still has to pass the verifier inside the gate.
 *
 *   rule "slow near people"
 *   when person_mm < 3m {
 *       cap speed 500
 *   }
 *   when person_mm < 1m or rain {
 *       cap speed 150
 *       cap force 1000
 *   }
 *
 * Caps: speed (mm/s), force (N), accel (mm/s^2).
 * Inputs: any input field in ctx.h, plus rain, night, maintenance, estop_test.
 * Numbers: 1500, 1.5m (=1500 mm), 3kmh (=833 mm/s), 0x10.
 * Operators: + - * / %, min(a,b), max(a,b), < <= > >= == !=, and, or, not.
 * Every `cap X v` lowers X to v only if v is below X's current value, so a
 * rule can never raise a cap, even by mistake.
 */
#ifndef RATCHET_RDL_H
#define RATCHET_RDL_H

#include "ratchet/isa.h"

typedef struct rdl_result {
    rt_insn_t *code;      /* malloc'd */
    size_t     n;
    char       name[64];  /* from `rule "..."`, may be empty */
    int        err_line;
    char       err[200];
} rdl_result_t;

int rdl_compile(const char *src, rdl_result_t *out);

#endif
