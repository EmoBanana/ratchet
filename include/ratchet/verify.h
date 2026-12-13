/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * verify.h - the rule checker. Nothing runs inside the gate until this
 * proves, for every possible input:
 *
 *   1. it finishes: every jump goes forward, so each instruction runs at
 *      most once, and the longest path is counted (worst-case time);
 *   2. it stays in its box: it reads only its inputs and its own stack,
 *      writes only the cap fields, never stores or compares pointers,
 *      never calls out;
 *   3. it only tightens: every value it can store in a cap is at or
 *      below the machine's factory maximum, and it lowers at least one
 *      cap on some path (a rule that can never lower anything is refused).
 *
 * Point 3 is checked with interval (range) analysis over a single pass,
 * which is exact enough because forward-only code is a DAG already in
 * topological order. Independently, the gate combines rules by taking the
 * minimum, so a rule can never loosen another rule's limit.
 */
#ifndef RATCHET_VERIFY_H
#define RATCHET_VERIFY_H

#include "ratchet/isa.h"
#include "ratchet/ctx.h"

typedef enum rt_verr {
    RT_V_OK = 0,
    RT_V_EMPTY,          /* no instructions                                  */
    RT_V_TOO_BIG,        /* more than RT_MAX_INSNS                           */
    RT_V_BAD_OPCODE,     /* call, atomic, byte swap, unknown...              */
    RT_V_BAD_REG,        /* register number > 10, or writes r10              */
    RT_V_BACK_JUMP,      /* a jump backwards or to itself: could loop        */
    RT_V_JUMP_RANGE,     /* a jump outside the program or into a 2-slot insn */
    RT_V_FALLS_OFF,      /* execution can run past the last instruction      */
    RT_V_UNINIT_REG,     /* reads a register nobody set                      */
    RT_V_BAD_MEM,        /* memory access outside its box or misaligned      */
    RT_V_WRITE_INPUT,    /* tries to change a sensor/command input           */
    RT_V_POINTER,        /* stores, compares or does maths on a pointer      */
    RT_V_RAISES_LIMIT,   /* may store a cap above the factory maximum        */
    RT_V_NO_EFFECT,      /* never lowers any cap: refused as a no-op         */
    RT_V_NOMEM
} rt_verr_t;

typedef struct rt_verify_report {
    rt_verr_t code;
    int       pc;                   /* instruction at fault, -1 if none  */
    char      msg[320];             /* plain-English reason              */
    uint32_t  n_insns;              /* slots                             */
    uint32_t  wcet_insns;           /* longest feasible path, in insns   */
    uint32_t  caps_mask;            /* bit i: cap i lowered on some path */
    uint32_t  cap_upper[RT_NUM_CAPS];/* largest value it can store, per cap */
    uint32_t  cap_lower[RT_NUM_CAPS];/* smallest value it can store, per cap */
} rt_verify_report_t;

int         rt_verify(const rt_insn_t *code, size_t n, const rt_limits_t *lim,
                      rt_verify_report_t *rep);
const char *rt_verr_name(rt_verr_t e);

#endif
