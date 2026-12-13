/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * verify.c - static checker for rule bytecode. See verify.h for what it
 * proves. Design notes:
 *
 *  - Pass 1 (structure) looks at every slot, reachable or not: opcode
 *    whitelist, register numbers, jump targets strictly forward and in range,
 *    no jump into the second half of a 64-bit immediate load.
 *  - Pass 2 (values) is abstract interpretation. Because every jump goes
 *    forward, program order is a topological order of the control-flow
 *    graph, so one linear sweep visits each instruction after all of its
 *    predecessors. Each register is tracked as {uninit | scalar[lo,hi] |
 *    ctx pointer+off | stack pointer+off}. Conditional jumps narrow the
 *    ranges on each side, and an edge whose ranges become empty is dead.
 *  - Pass 3 computes the longest feasible path (worst-case instructions).
 */
#include "ratchet/verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define U64MAX 0xFFFFFFFFFFFFFFFFull
#define U32MAX 0xFFFFFFFFull

enum { T_UNINIT = 0, T_SCALAR, T_CTX, T_STACK };

typedef struct {
    uint8_t  type;
    int64_t  off;      /* pointers */
    uint64_t lo, hi;   /* scalars: unsigned range */
} areg_t;

typedef struct {
    uint8_t live;
    areg_t  r[RT_NREGS];
} astate_t;

typedef struct {
    const rt_insn_t   *code;
    size_t             n;
    const rt_limits_t *lim;
    rt_verify_report_t *rep;
    astate_t          *st;     /* n entries */
    uint8_t           *second; /* 1 = second slot of LDDW */
    int32_t           *succ;   /* 2 per insn, -1 = none */
} vctx_t;

static const char *reg_name(int r)
{
    static const char *names[] = {"r0","r1","r2","r3","r4","r5","r6","r7","r8","r9","r10"};
    return (r >= 0 && r < RT_NREGS) ? names[r] : "r?";
}

static int fail(vctx_t *v, rt_verr_t code, int pc, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

#include <stdarg.h>
static int fail(vctx_t *v, rt_verr_t code, int pc, const char *fmt, ...)
{
    va_list ap;
    int k;
    v->rep->code = code;
    v->rep->pc = pc;
    if (pc >= 0)
        k = snprintf(v->rep->msg, sizeof v->rep->msg, "%s at instruction %d: ",
                     rt_verr_name(code), pc);
    else
        k = snprintf(v->rep->msg, sizeof v->rep->msg, "%s: ", rt_verr_name(code));
    if (k < 0) k = 0;
    if ((size_t)k < sizeof v->rep->msg) {
        va_start(ap, fmt);
        vsnprintf(v->rep->msg + k, sizeof v->rep->msg - (size_t)k, fmt, ap);
        va_end(ap);
    }
    return -1;
}

const char *rt_verr_name(rt_verr_t e)
{
    switch (e) {
    case RT_V_OK:           return "OK";
    case RT_V_EMPTY:        return "EMPTY";
    case RT_V_TOO_BIG:      return "TOO_BIG";
    case RT_V_BAD_OPCODE:   return "BAD_OPCODE";
    case RT_V_BAD_REG:      return "BAD_REGISTER";
    case RT_V_BACK_JUMP:    return "BACKWARD_JUMP";
    case RT_V_JUMP_RANGE:   return "JUMP_OUT_OF_RANGE";
    case RT_V_FALLS_OFF:    return "FALLS_OFF_END";
    case RT_V_UNINIT_REG:   return "UNSET_REGISTER";
    case RT_V_BAD_MEM:      return "OUT_OF_BOUNDS";
    case RT_V_WRITE_INPUT:  return "WRITES_INPUT";
    case RT_V_POINTER:      return "POINTER_MISUSE";
    case RT_V_RAISES_LIMIT: return "RAISES_LIMIT";
    case RT_V_NO_EFFECT:    return "NO_EFFECT";
    case RT_V_NOMEM:        return "NO_MEMORY";
    }
    return "UNKNOWN";
}

/* ------------------------------------------------------------------ */
/* pass 1: structure                                                   */

static int is_cond_jmp_op(uint8_t opc)
{
    switch (opc) {
    case RT_JEQ: case RT_JGT: case RT_JGE: case RT_JSET: case RT_JNE:
    case RT_JSGT: case RT_JSGE: case RT_JLT: case RT_JLE: case RT_JSLT: case RT_JSLE:
        return 1;
    }
    return 0;
}

static int check_structure(vctx_t *v)
{
    size_t pc;
    for (pc = 0; pc < v->n; pc++) {
        const rt_insn_t *i = &v->code[pc];
        uint8_t cls = RT_CLS(i->op);
        int dst = RT_DST(i), src = RT_SRC(i);
        if (v->second[pc]) continue;
        if (dst >= RT_NREGS || src >= RT_NREGS)
            return fail(v, RT_V_BAD_REG, (int)pc, "register number out of range (only r0..r10 exist)");
        switch (cls) {
        case RT_ALU: case RT_ALU64: {
            uint8_t opc = RT_OPC(i->op);
            if (opc == RT_END || opc > RT_ARSH)
                return fail(v, RT_V_BAD_OPCODE, (int)pc, "unsupported arithmetic opcode 0x%02x", i->op);
            if (dst == RT_REG_FP)
                return fail(v, RT_V_BAD_REG, (int)pc, "r10 is the read-only stack pointer");
            if (opc == RT_NEG && RT_SRCBIT(i->op))
                return fail(v, RT_V_BAD_OPCODE, (int)pc, "bad negate encoding");
            break;
        }
        case RT_LDX:
            if (RT_MODE(i->op) != RT_MEM)
                return fail(v, RT_V_BAD_OPCODE, (int)pc, "only plain memory loads are allowed");
            if (dst == RT_REG_FP)
                return fail(v, RT_V_BAD_REG, (int)pc, "r10 is the read-only stack pointer");
            break;
        case RT_ST: case RT_STX:
            if (RT_MODE(i->op) != RT_MEM)
                return fail(v, RT_V_BAD_OPCODE, (int)pc, "atomic and other store modes are not allowed");
            break;
        case RT_LD:
            if (i->op != RT_LDDW || src != 0)
                return fail(v, RT_V_BAD_OPCODE, (int)pc, "only the plain 64-bit constant load is allowed (no map or packet loads)");
            if (pc + 1 >= v->n)
                return fail(v, RT_V_JUMP_RANGE, (int)pc, "64-bit constant load is cut off at the end");
            if (dst == RT_REG_FP)
                return fail(v, RT_V_BAD_REG, (int)pc, "r10 is the read-only stack pointer");
            v->second[pc + 1] = 1;
            break;
        case RT_JMP: case RT_JMP32: {
            uint8_t opc = RT_OPC(i->op);
            if (opc == RT_CALL)
                return fail(v, RT_V_BAD_OPCODE, (int)pc, "calls are not allowed: a rule can only compute caps from its inputs");
            if (opc == RT_EXIT) {
                if (cls != RT_JMP) return fail(v, RT_V_BAD_OPCODE, (int)pc, "bad exit encoding");
                break;
            }
            if (opc == RT_JA) {
                if (cls != RT_JMP) return fail(v, RT_V_BAD_OPCODE, (int)pc, "bad jump encoding");
            } else if (!is_cond_jmp_op(opc)) {
                return fail(v, RT_V_BAD_OPCODE, (int)pc, "unknown jump opcode 0x%02x", i->op);
            }
            if (i->off < 0)
                return fail(v, RT_V_BACK_JUMP, (int)pc,
                    "jumps backwards by %d; backward jumps could loop forever, so rules may only jump forward", -i->off);
            if ((size_t)(pc + 1 + (size_t)i->off) >= v->n)
                return fail(v, RT_V_JUMP_RANGE, (int)pc, "jumps past the end of the rule");
            break;
        }
        default:
            return fail(v, RT_V_BAD_OPCODE, (int)pc, "unknown opcode 0x%02x", i->op);
        }
    }
    /* second pass for targets landing in the middle of an LDDW */
    for (pc = 0; pc < v->n; pc++) {
        const rt_insn_t *i = &v->code[pc];
        uint8_t cls = RT_CLS(i->op);
        if (v->second[pc]) continue;
        if ((cls == RT_JMP || cls == RT_JMP32) && RT_OPC(i->op) != RT_EXIT) {
            size_t t = pc + 1 + (size_t)i->off;
            if (v->second[t])
                return fail(v, RT_V_JUMP_RANGE, (int)pc, "jumps into the middle of a 64-bit constant load");
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* pass 2: values                                                      */

static areg_t scalar(uint64_t lo, uint64_t hi) { areg_t r; r.type = T_SCALAR; r.off = 0; r.lo = lo; r.hi = hi; return r; }
static areg_t full(int is64) { return scalar(0, is64 ? U64MAX : U32MAX); }

static void join(astate_t *dst, const astate_t *src)
{
    int k;
    if (!src->live) return;
    if (!dst->live) { *dst = *src; return; }
    for (k = 0; k < RT_NREGS; k++) {
        areg_t *a = &dst->r[k];
        const areg_t *b = &src->r[k];
        if (a->type != b->type) { a->type = T_UNINIT; continue; }
        if (a->type == T_CTX || a->type == T_STACK) {
            if (a->off != b->off) a->type = T_UNINIT;
            continue;
        }
        if (a->type == T_SCALAR) {
            if (b->lo < a->lo) a->lo = b->lo;
            if (b->hi > a->hi) a->hi = b->hi;
        }
    }
}

static int need_scalar(vctx_t *v, int pc, const areg_t *r, int regno, const char *what)
{
    if (r->type == T_UNINIT)
        return fail(v, RT_V_UNINIT_REG, pc, "%s reads %s, which has no value on some path", what, reg_name(regno));
    if (r->type != T_SCALAR)
        return fail(v, RT_V_POINTER, pc, "%s uses pointer %s as a number; pointers can't be compared, stored or used in maths", what, reg_name(regno));
    return 0;
}

static uint64_t mask_for(int is64) { return is64 ? U64MAX : U32MAX; }

static uint64_t ones_up_to(uint64_t x) /* smallest 2^k-1 >= x */
{
    uint64_t m = x;
    m |= m >> 1; m |= m >> 2; m |= m >> 4; m |= m >> 8; m |= m >> 16; m |= m >> 32;
    return m;
}

static areg_t alu_range(uint8_t opc, int is64, int is_k, areg_t a, areg_t b, int32_t imm)
{
    uint64_t lim = mask_for(is64);
    unsigned width = is64 ? 64u : 32u;
    if (!is64) {
        if (a.hi > U32MAX) a = scalar(0, U32MAX);
        if (b.hi > U32MAX) b = scalar(0, U32MAX);
    }
    switch (opc) {
    case RT_ADD:
        if (a.hi > lim - b.hi) return full(is64);
        return scalar(a.lo + b.lo, a.hi + b.hi);
    case RT_SUB:
        if (a.lo >= b.hi) return scalar(a.lo - b.hi, a.hi - b.lo);
        return full(is64);
    case RT_MUL:
        if (b.hi != 0 && a.hi > lim / b.hi) return full(is64);
        return scalar(a.lo * b.lo, a.hi * b.hi);
    case RT_DIV:
        if (is_k) {
            if (b.lo == 0) return scalar(0, 0);
            return scalar(a.lo / b.lo, a.hi / b.lo);
        }
        if (b.lo > 0) return scalar(a.lo / b.hi, a.hi / b.lo);
        return scalar(0, a.hi);
    case RT_MOD:
        if (is_k) {
            if (b.lo == 0) return a;
            if (a.hi < b.lo) return a;
            return scalar(0, b.lo - 1 < a.hi ? b.lo - 1 : a.hi);
        }
        return scalar(0, a.hi);
    case RT_AND:
        return scalar(0, a.hi < b.hi ? a.hi : b.hi);
    case RT_OR:
        return scalar(a.lo > b.lo ? a.lo : b.lo, ones_up_to(a.hi | b.hi) & lim);
    case RT_XOR:
        return scalar(0, ones_up_to(a.hi | b.hi) & lim);
    case RT_LSH:
        if (is_k) {
            unsigned sh = (unsigned)imm & (width - 1);
            if (a.hi > (lim >> sh)) return full(is64);
            return scalar(a.lo << sh, a.hi << sh);
        }
        if (a.hi == 0) return scalar(0, 0);
        return full(is64);
    case RT_RSH:
        if (is_k) {
            unsigned sh = (unsigned)imm & (width - 1);
            return scalar(a.lo >> sh, a.hi >> sh);
        }
        if (b.hi < width) return scalar(a.lo >> b.hi, a.hi >> b.lo);
        return scalar(0, a.hi);
    case RT_ARSH:
        if (a.hi <= (lim >> 1)) { /* sign bit clear on every path: same as RSH */
            if (is_k) {
                unsigned sh = (unsigned)imm & (width - 1);
                return scalar(a.lo >> sh, a.hi >> sh);
            }
            return scalar(0, a.hi);
        }
        return full(is64);
    case RT_NEG:
        if (a.lo == 0 && a.hi == 0) return scalar(0, 0);
        return full(is64);
    }
    return full(is64);
}

static int do_alu(vctx_t *v, int pc, astate_t *s, const rt_insn_t *i)
{
    int is64 = RT_CLS(i->op) == RT_ALU64;
    int is_k = RT_SRCBIT(i->op) == RT_K;
    uint8_t opc = RT_OPC(i->op);
    int d = RT_DST(i), sr = RT_SRC(i);
    areg_t *dr = &s->r[d];
    areg_t b;

    if (opc == RT_MOV) {
        if (is_k) {
            uint64_t val = is64 ? (uint64_t)(int64_t)i->imm : (uint64_t)(uint32_t)i->imm;
            *dr = scalar(val, val);
            return 0;
        }
        if (s->r[sr].type == T_UNINIT)
            return fail(v, RT_V_UNINIT_REG, pc, "copies %s, which has no value on some path", reg_name(sr));
        if (s->r[sr].type != T_SCALAR) {
            if (!is64) return fail(v, RT_V_POINTER, pc, "truncates pointer %s to 32 bits", reg_name(sr));
            *dr = s->r[sr];
            return 0;
        }
        *dr = s->r[sr];
        if (!is64 && dr->hi > U32MAX) *dr = scalar(0, U32MAX);
        return 0;
    }

    if (dr->type == T_UNINIT)
        return fail(v, RT_V_UNINIT_REG, pc, "does maths on %s, which has no value on some path", reg_name(d));

    if (dr->type == T_CTX || dr->type == T_STACK) {
        /* only ptr +/- constant is allowed, so every address stays known */
        if (is64 && is_k && (opc == RT_ADD || opc == RT_SUB)) {
            int64_t delta = opc == RT_ADD ? (int64_t)i->imm : -(int64_t)i->imm;
            dr->off += delta;
            if (dr->off > 4096 || dr->off < -4096)
                return fail(v, RT_V_BAD_MEM, pc, "moves pointer %s far outside its box", reg_name(d));
            return 0;
        }
        return fail(v, RT_V_POINTER, pc, "only adding or subtracting a constant is allowed on pointer %s", reg_name(d));
    }

    if (is_k) {
        uint64_t k = is64 ? (uint64_t)(int64_t)i->imm : (uint64_t)(uint32_t)i->imm;
        b = scalar(k, k);
    } else {
        if (need_scalar(v, pc, &s->r[sr], sr, "arithmetic")) return -1;
        b = s->r[sr];
    }
    *dr = alu_range(opc, is64, is_k, *dr, b, i->imm);
    return 0;
}

static uint64_t size_bytes(uint8_t op)
{
    switch (RT_SIZE(op)) {
    case RT_B: return 1;
    case RT_H: return 2;
    case RT_W: return 4;
    default:   return 8;
    }
}

static uint64_t max_for_size(uint64_t sz) { return sz == 8 ? U64MAX : ((1ull << (sz * 8)) - 1); }

static const char *ctx_field_name(int64_t addr)
{
    const rt_field_t *f = rt_field_by_offset((uint32_t)addr);
    return f ? f->name : "a reserved field";
}

static int check_access(vctx_t *v, int pc, const areg_t *p, int regno, int16_t off,
                        uint64_t sz, int is_store, int64_t *addr_out)
{
    int64_t addr;
    if (p->type == T_UNINIT)
        return fail(v, RT_V_UNINIT_REG, pc, "uses %s as an address but it has no value on some path", reg_name(regno));
    if (p->type == T_SCALAR)
        return fail(v, RT_V_BAD_MEM, pc, "uses a plain number in %s as an address; a rule may only reach its own inputs, caps and stack", reg_name(regno));
    addr = p->off + off;
    if (addr % (int64_t)sz != 0)
        return fail(v, RT_V_BAD_MEM, pc, "misaligned %llu-byte access", (unsigned long long)sz);
    if (p->type == T_CTX) {
        if (addr < 0 || addr + (int64_t)sz > (int64_t)RT_CTX_SIZE)
            return fail(v, RT_V_BAD_MEM, pc, "reaches byte %lld, outside the %u-byte rule context", (long long)addr, RT_CTX_SIZE);
        if (is_store && addr < (int64_t)RT_CTX_INPUT_END)
            return fail(v, RT_V_WRITE_INPUT, pc,
                "tries to change the input %s; inputs are what the sensors and operator report, and a rule may only lower caps",
                ctx_field_name(addr));
    } else {
        if (addr < -(int64_t)RT_STACK_SIZE || addr + (int64_t)sz > 0)
            return fail(v, RT_V_BAD_MEM, pc, "reaches stack offset %lld, outside its %d-byte stack", (long long)addr, RT_STACK_SIZE);
    }
    *addr_out = addr;
    return 0;
}

static int do_load(vctx_t *v, int pc, astate_t *s, const rt_insn_t *i)
{
    uint64_t sz = size_bytes(i->op);
    int64_t addr;
    const areg_t *p = &s->r[RT_SRC(i)];
    int ptype = p->type;
    if (check_access(v, pc, p, RT_SRC(i), i->off, sz, 0, &addr)) return -1;
    if (ptype == T_CTX && sz == 4 && addr >= (int64_t)RT_CTX_OUTPUT_BEGIN) {
        /* reading back a cap: invariant says it is never above its max */
        uint32_t idx = (uint32_t)(addr - RT_CTX_OUTPUT_BEGIN) / 4;
        s->r[RT_DST(i)] = scalar(0, v->lim->cap_max[idx]);
    } else {
        s->r[RT_DST(i)] = scalar(0, max_for_size(sz));
    }
    return 0;
}

static int do_store(vctx_t *v, int pc, astate_t *s, const rt_insn_t *i)
{
    uint64_t sz = size_bytes(i->op);
    int64_t addr;
    const areg_t *p = &s->r[RT_DST(i)];
    int ptype = p->type;
    areg_t val;
    if (RT_CLS(i->op) == RT_STX) {
        const areg_t *sv = &s->r[RT_SRC(i)];
        if (sv->type == T_UNINIT)
            return fail(v, RT_V_UNINIT_REG, pc, "stores %s, which has no value on some path", reg_name(RT_SRC(i)));
        if (sv->type != T_SCALAR)
            return fail(v, RT_V_POINTER, pc, "stores pointer %s to memory; pointers must never leave registers", reg_name(RT_SRC(i)));
        val = *sv;
    } else {
        uint64_t k = sz == 8 ? (uint64_t)(int64_t)i->imm
                             : ((uint64_t)(uint32_t)i->imm & max_for_size(sz));
        val = scalar(k, k);
    }
    if (check_access(v, pc, p, RT_DST(i), i->off, sz, 1, &addr)) return -1;
    if (ptype == T_CTX) {
        uint32_t idx;
        const rt_field_t *f;
        uint64_t vhi, vlo;
        if (sz != 4)
            return fail(v, RT_V_BAD_MEM, pc, "caps must be written 32 bits at a time");
        idx = (uint32_t)(addr - RT_CTX_OUTPUT_BEGIN) / 4;
        f = rt_field_by_offset((uint32_t)addr);
        /* the low 32 bits are what lands in memory */
        if (val.hi > U32MAX) { vlo = 0; vhi = U32MAX; }
        else { vlo = val.lo; vhi = val.hi; }
        if (vhi > v->lim->cap_max[idx]) {
            if (vlo == vhi)
                return fail(v, RT_V_RAISES_LIMIT, pc,
                    "sets %s to %llu, above the factory maximum of %u; rules may only lower limits",
                    f ? f->name : "a cap", (unsigned long long)vhi, v->lim->cap_max[idx]);
            return fail(v, RT_V_RAISES_LIMIT, pc,
                "may set %s to any value up to %llu, above the factory maximum of %u; add a bound (for example `when ... > N` or min(..., N)) so the value can never exceed it",
                f ? f->name : "a cap", (unsigned long long)vhi, v->lim->cap_max[idx]);
        }
        if (!(v->rep->caps_mask & (1u << idx))) {
            v->rep->cap_upper[idx] = (uint32_t)vhi;
            v->rep->cap_lower[idx] = (uint32_t)vlo;
        } else {
            if ((uint32_t)vhi > v->rep->cap_upper[idx]) v->rep->cap_upper[idx] = (uint32_t)vhi;
            if ((uint32_t)vlo < v->rep->cap_lower[idx]) v->rep->cap_lower[idx] = (uint32_t)vlo;
        }
        v->rep->caps_mask |= 1u << idx;
    }
    return 0;
}

/* --- branch refinement ------------------------------------------ */

typedef struct { uint64_t lo, hi; } rng_t;

/* assert x < y */
static int r_lt(rng_t *x, rng_t *y)
{
    if (y->hi == 0) return 0;
    if (x->hi > y->hi - 1) x->hi = y->hi - 1;
    if (x->lo == U64MAX) return 0;
    if (y->lo < x->lo + 1) y->lo = x->lo + 1;
    return x->lo <= x->hi && y->lo <= y->hi;
}
/* assert x <= y */
static int r_le(rng_t *x, rng_t *y)
{
    if (x->hi > y->hi) x->hi = y->hi;
    if (y->lo < x->lo) y->lo = x->lo;
    return x->lo <= x->hi && y->lo <= y->hi;
}
static int r_eq(rng_t *x, rng_t *y)
{
    uint64_t lo = x->lo > y->lo ? x->lo : y->lo;
    uint64_t hi = x->hi < y->hi ? x->hi : y->hi;
    if (lo > hi) return 0;
    x->lo = y->lo = lo; x->hi = y->hi = hi;
    return 1;
}
static int r_ne(rng_t *x, rng_t *y)
{
    if (x->lo == x->hi && y->lo == y->hi && x->lo == y->lo) return 0;
    if (y->lo == y->hi) {
        if (x->lo == y->lo) x->lo++;
        else if (x->hi == y->lo) x->hi--;
    }
    if (x->lo == x->hi) {
        if (y->lo == x->lo) y->lo++;
        else if (y->hi == x->lo) y->hi--;
    }
    return x->lo <= x->hi && y->lo <= y->hi;
}

/* apply "condition holds" (taken=1) or "fails" (taken=0); returns feasible */
static int refine(uint8_t opc, int taken, rng_t *a, rng_t *b)
{
    switch (opc) {
    case RT_JEQ:  return taken ? r_eq(a, b) : r_ne(a, b);
    case RT_JNE:  return taken ? r_ne(a, b) : r_eq(a, b);
    case RT_JGT: case RT_JSGT: return taken ? r_lt(b, a) : r_le(a, b);
    case RT_JGE: case RT_JSGE: return taken ? r_le(b, a) : r_lt(a, b);
    case RT_JLT: case RT_JSLT: return taken ? r_lt(a, b) : r_le(b, a);
    case RT_JLE: case RT_JSLE: return taken ? r_le(a, b) : r_lt(b, a);
    }
    return 1; /* JSET: no refinement */
}

static int is_signed_jmp(uint8_t opc)
{
    return opc == RT_JSGT || opc == RT_JSGE || opc == RT_JSLT || opc == RT_JSLE;
}

static void propagate(vctx_t *v, int from, size_t to, const astate_t *s, int slot)
{
    join(&v->st[to], s);
    v->succ[from * 2 + slot] = (int32_t)to;
}

static int do_branch(vctx_t *v, int pc, const astate_t *s, const rt_insn_t *i)
{
    uint8_t opc = RT_OPC(i->op);
    int is32 = RT_CLS(i->op) == RT_JMP32;
    int is_k = RT_SRCBIT(i->op) == RT_K;
    int d = RT_DST(i), sr = RT_SRC(i);
    size_t target = (size_t)pc + 1 + (size_t)i->off;
    rng_t a, b;
    uint64_t bound;
    int can_refine;
    int side;

    if (need_scalar(v, pc, &s->r[d], d, "comparison")) return -1;
    if (!is_k && need_scalar(v, pc, &s->r[sr], sr, "comparison")) return -1;

    a.lo = s->r[d].lo; a.hi = s->r[d].hi;
    if (is_k) {
        uint64_t k = is32 ? (uint64_t)(uint32_t)i->imm : (uint64_t)(int64_t)i->imm;
        b.lo = b.hi = k;
    } else {
        b.lo = s->r[sr].lo; b.hi = s->r[sr].hi;
    }
    /* Unsigned refinement is exact for unsigned jumps when both sides fit
     * the compared width. Signed jumps agree with unsigned ones when both
     * sides are non-negative in that width. Otherwise, don't refine. */
    bound = is32 ? U32MAX : U64MAX;
    if (is_signed_jmp(opc)) bound = is32 ? 0x7FFFFFFFull : 0x7FFFFFFFFFFFFFFFull;
    can_refine = a.hi <= bound && b.hi <= bound && opc != RT_JSET;

    for (side = 1; side >= 0; side--) { /* 1 = taken, 0 = fall through */
        astate_t ns = *s;
        rng_t ra = a, rb = b;
        size_t to = side ? target : (size_t)pc + 1;
        if (can_refine) {
            if (!refine(opc, side, &ra, &rb)) continue; /* dead edge */
            ns.r[d].lo = ra.lo; ns.r[d].hi = ra.hi;
            if (!is_k) { ns.r[sr].lo = rb.lo; ns.r[sr].hi = rb.hi; }
        }
        if (to >= v->n)
            return fail(v, RT_V_FALLS_OFF, pc, "execution can run past the last instruction");
        propagate(v, pc, to, &ns, side ? 1 : 0);
    }
    return 0;
}

/* ------------------------------------------------------------------ */

int rt_verify(const rt_insn_t *code, size_t n, const rt_limits_t *lim, rt_verify_report_t *rep)
{
    vctx_t v;
    size_t pc;
    uint32_t *len;
    int rc = -1;
    int saw_exit = 0;

    memset(rep, 0, sizeof *rep);
    rep->pc = -1;
    rep->n_insns = (uint32_t)n;
    memset(&v, 0, sizeof v);
    v.code = code; v.n = n; v.lim = lim; v.rep = rep;

    if (n == 0) return fail(&v, RT_V_EMPTY, 0, "the rule has no instructions");
    if (n > RT_MAX_INSNS)
        return fail(&v, RT_V_TOO_BIG, 0, "%zu instructions, more than the limit of %d", n, RT_MAX_INSNS);

    v.st = calloc(n, sizeof *v.st);
    v.second = calloc(n, 1);
    v.succ = malloc(n * 2 * sizeof *v.succ);
    len = calloc(n, sizeof *len);
    if (!v.st || !v.second || !v.succ || !len) { fail(&v, RT_V_NOMEM, 0, "out of memory"); goto out; }
    for (pc = 0; pc < n * 2; pc++) v.succ[pc] = -1;

    if (check_structure(&v)) goto out;

    v.st[0].live = 1;
    v.st[0].r[1].type = T_CTX;
    v.st[0].r[RT_REG_FP].type = T_STACK;

    for (pc = 0; pc < n; pc++) {
        astate_t s;
        const rt_insn_t *i = &code[pc];
        uint8_t cls = RT_CLS(i->op);
        if (v.second[pc] || !v.st[pc].live) continue;
        s = v.st[pc];
        switch (cls) {
        case RT_ALU: case RT_ALU64:
            if (do_alu(&v, (int)pc, &s, i)) goto out;
            if (pc + 1 >= n) { fail(&v, RT_V_FALLS_OFF, (int)pc, "execution can run past the last instruction"); goto out; }
            propagate(&v, (int)pc, pc + 1, &s, 0);
            break;
        case RT_LD: {
            uint64_t val = (uint64_t)(uint32_t)i->imm | ((uint64_t)(uint32_t)code[pc + 1].imm << 32);
            s.r[RT_DST(i)] = scalar(val, val);
            if (pc + 2 >= n) { fail(&v, RT_V_FALLS_OFF, (int)pc, "execution can run past the last instruction"); goto out; }
            propagate(&v, (int)pc, pc + 2, &s, 0);
            break;
        }
        case RT_LDX:
            if (do_load(&v, (int)pc, &s, i)) goto out;
            if (pc + 1 >= n) { fail(&v, RT_V_FALLS_OFF, (int)pc, "execution can run past the last instruction"); goto out; }
            propagate(&v, (int)pc, pc + 1, &s, 0);
            break;
        case RT_ST: case RT_STX:
            if (do_store(&v, (int)pc, &s, i)) goto out;
            if (pc + 1 >= n) { fail(&v, RT_V_FALLS_OFF, (int)pc, "execution can run past the last instruction"); goto out; }
            propagate(&v, (int)pc, pc + 1, &s, 0);
            break;
        case RT_JMP: case RT_JMP32: {
            uint8_t opc = RT_OPC(i->op);
            if (opc == RT_EXIT) {
                if (s.r[0].type == T_UNINIT) { fail(&v, RT_V_UNINIT_REG, (int)pc, "exits without setting r0 (the reason code)"); goto out; }
                if (s.r[0].type != T_SCALAR) { fail(&v, RT_V_POINTER, (int)pc, "returns a pointer in r0"); goto out; }
                saw_exit = 1;
            } else if (opc == RT_JA) {
                propagate(&v, (int)pc, pc + 1 + (size_t)i->off, &s, 1);
            } else {
                if (do_branch(&v, (int)pc, &s, i)) goto out;
            }
            break;
        }
        }
    }

    if (!saw_exit) { fail(&v, RT_V_FALLS_OFF, -1, "no path reaches an exit"); goto out; }
    if ((rep->caps_mask & ((1u << RT_CAP_RESERVED) - 1u)) == 0) {
        fail(&v, RT_V_NO_EFFECT, -1,
             "this rule can never lower any limit, so loading it would change nothing. "
             "A rule that tries to raise or remove limits ends up here: limits can only be removed by a supervisor's signed approval");
        goto out;
    }

    /* pass 3: longest feasible path, walking backwards over the DAG */
    for (pc = n; pc-- > 0;) {
        uint32_t best = 0;
        int k;
        if (v.second[pc] || !v.st[pc].live) continue;
        for (k = 0; k < 2; k++) {
            int32_t t = v.succ[pc * 2 + k];
            if (t >= 0 && len[t] > best) best = len[t];
        }
        len[pc] = best + 1;
    }
    rep->wcet_insns = len[0];
    rep->code = RT_V_OK;
    snprintf(rep->msg, sizeof rep->msg, "OK: %zu instructions, at most %u run per check", n, len[0]);
    rc = 0;
out:
    free(v.st); free(v.second); free(v.succ); free(len);
    return rc;
}
