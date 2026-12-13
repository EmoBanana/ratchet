/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * vm.h - runs a verified rule. The interpreter keeps its own cheap bounds
 * checks as a second, independent guard: if one ever fires, the gate treats
 * the rule as "cap everything to zero" (fail closed).
 */
#ifndef RATCHET_VM_H
#define RATCHET_VM_H

#include "ratchet/isa.h"
#include "ratchet/ctx.h"

enum {
    RT_VM_OK = 0,
    RT_VM_FAULT_MEM = -1,
    RT_VM_FAULT_OP = -2,
    RT_VM_FAULT_BUDGET = -3,
    RT_VM_FAULT_PC = -4
};

/* Run `code` on `ctx`. Returns RT_VM_OK and sets *ret (the rule's r0, used
 * as a reason code in logs), or a negative fault. *executed gets the
 * number of instructions actually run (may be NULL). */
int rt_vm_run(const rt_insn_t *code, size_t n, ratchet_ctx_t *ctx,
              uint64_t *ret, uint32_t *executed);

#endif
