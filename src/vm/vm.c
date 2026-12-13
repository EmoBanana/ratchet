/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * vm.c - interpreter for verified rules. Semantics follow eBPF:
 * 32-bit ALU ops zero the upper half, x/0 = 0, x%0 = x, shift amounts are
 * masked to the operand width.
 *
 * It re-checks every memory access and the instruction budget even though
 * the verifier already proved them. Those checks are a few compares per
 * instruction; they are a second, independent guard, not the main one.
 */
#include "ratchet/vm.h"

#include <string.h>

#define U32(x) ((uint32_t)(x))

static inline int mem_ok(uintptr_t addr, uint64_t sz, uintptr_t ctx, uintptr_t stk, int store)
{
    if (addr >= ctx && addr + sz <= ctx + RT_CTX_SIZE) {
        if (store && addr < ctx + RT_CTX_INPUT_END) return 0;
        return (addr & (sz - 1)) == 0;
    }
    if (addr >= stk && addr + sz <= stk + RT_STACK_SIZE) return (addr & (sz - 1)) == 0;
    return 0;
}

static inline uint64_t ld(uintptr_t a, uint64_t sz)
{
    switch (sz) {
    case 1: return *(const uint8_t *)a;
    case 2: return *(const uint16_t *)a;
    case 4: return *(const uint32_t *)a;
    default: return *(const uint64_t *)a;
    }
}

static inline void st(uintptr_t a, uint64_t sz, uint64_t v)
{
    switch (sz) {
    case 1: *(uint8_t *)a = (uint8_t)v; break;
    case 2: *(uint16_t *)a = (uint16_t)v; break;
    case 4: *(uint32_t *)a = (uint32_t)v; break;
    default: *(uint64_t *)a = v; break;
    }
}

static inline uint64_t szof(uint8_t op)
{
    switch (RT_SIZE(op)) {
    case RT_B: return 1;
    case RT_H: return 2;
    case RT_W: return 4;
    default: return 8;
    }
}

static inline int cond(uint8_t opc, uint64_t a, uint64_t b, int is32)
{
    if (is32) { a = U32(a); b = U32(b); }
    switch (opc) {
    case RT_JEQ:  return a == b;
    case RT_JNE:  return a != b;
    case RT_JGT:  return a > b;
    case RT_JGE:  return a >= b;
    case RT_JLT:  return a < b;
    case RT_JLE:  return a <= b;
    case RT_JSET: return (a & b) != 0;
    case RT_JSGT: return is32 ? (int32_t)a >  (int32_t)b : (int64_t)a >  (int64_t)b;
    case RT_JSGE: return is32 ? (int32_t)a >= (int32_t)b : (int64_t)a >= (int64_t)b;
    case RT_JSLT: return is32 ? (int32_t)a <  (int32_t)b : (int64_t)a <  (int64_t)b;
    case RT_JSLE: return is32 ? (int32_t)a <= (int32_t)b : (int64_t)a <= (int64_t)b;
    }
    return 0;
}

int rt_vm_run(const rt_insn_t *code, size_t n, ratchet_ctx_t *ctx, uint64_t *ret, uint32_t *executed)
{
    uint64_t r[RT_NREGS];
    uint64_t stack[RT_STACK_SIZE / 8];
    uintptr_t cx = (uintptr_t)ctx, sk = (uintptr_t)stack;
    size_t pc = 0;
    uint32_t count = 0;

    memset(r, 0, sizeof r);
    memset(stack, 0, sizeof stack);
    r[1] = (uint64_t)cx;
    r[RT_REG_FP] = (uint64_t)(sk + RT_STACK_SIZE);

    for (;;) {
        const rt_insn_t *i;
        uint8_t op, cls, opc;
        int d, s;
        if (pc >= n) { if (executed) *executed = count; return RT_VM_FAULT_PC; }
        if (++count > n) { if (executed) *executed = count; return RT_VM_FAULT_BUDGET; }
        i = &code[pc];
        op = i->op; cls = RT_CLS(op); opc = RT_OPC(op);
        d = RT_DST(i); s = RT_SRC(i);

        switch (cls) {
        case RT_ALU64: case RT_ALU: {
            int is64 = cls == RT_ALU64;
            uint64_t b = RT_SRCBIT(op) == RT_X ? r[s]
                       : (is64 ? (uint64_t)(int64_t)i->imm : (uint64_t)(uint32_t)i->imm);
            uint64_t a = r[d];
            uint64_t res;
            if (!is64) { a = U32(a); b = U32(b); }
            switch (opc) {
            case RT_ADD: res = a + b; break;
            case RT_SUB: res = a - b; break;
            case RT_MUL: res = a * b; break;
            case RT_DIV: res = b ? a / b : 0; break;
            case RT_MOD: res = b ? a % b : a; break;
            case RT_OR:  res = a | b; break;
            case RT_AND: res = a & b; break;
            case RT_XOR: res = a ^ b; break;
            case RT_LSH: res = a << (b & (is64 ? 63 : 31)); break;
            case RT_RSH: res = a >> (b & (is64 ? 63 : 31)); break;
            case RT_ARSH:
                res = is64 ? (uint64_t)((int64_t)a >> (b & 63))
                           : (uint64_t)(uint32_t)((int32_t)a >> (b & 31));
                break;
            case RT_NEG: res = 0 - a; break;
            case RT_MOV: res = b; break;
            default: if (executed) *executed = count; return RT_VM_FAULT_OP;
            }
            r[d] = is64 ? res : U32(res);
            pc++;
            break;
        }
        case RT_LD:
            if (op != RT_LDDW || pc + 1 >= n) { if (executed) *executed = count; return RT_VM_FAULT_OP; }
            r[d] = (uint64_t)(uint32_t)i->imm | ((uint64_t)(uint32_t)code[pc + 1].imm << 32);
            pc += 2;
            break;
        case RT_LDX: {
            uint64_t sz = szof(op);
            uintptr_t a = (uintptr_t)(r[s] + (uint64_t)(int64_t)i->off);
            if (!mem_ok(a, sz, cx, sk, 0)) { if (executed) *executed = count; return RT_VM_FAULT_MEM; }
            r[d] = ld(a, sz);
            pc++;
            break;
        }
        case RT_ST: case RT_STX: {
            uint64_t sz = szof(op);
            uintptr_t a = (uintptr_t)(r[d] + (uint64_t)(int64_t)i->off);
            uint64_t v = cls == RT_STX ? r[s] : (uint64_t)(int64_t)i->imm;
            if (!mem_ok(a, sz, cx, sk, 1)) { if (executed) *executed = count; return RT_VM_FAULT_MEM; }
            st(a, sz, v);
            pc++;
            break;
        }
        case RT_JMP: case RT_JMP32:
            if (opc == RT_EXIT) {
                if (ret) *ret = r[0];
                if (executed) *executed = count;
                return RT_VM_OK;
            }
            if (opc == RT_CALL || i->off < 0) { if (executed) *executed = count; return RT_VM_FAULT_OP; }
            if (opc == RT_JA) { pc += 1 + (size_t)i->off; break; }
            {
                uint64_t b = RT_SRCBIT(op) == RT_X ? r[s]
                           : (cls == RT_JMP32 ? (uint64_t)(uint32_t)i->imm : (uint64_t)(int64_t)i->imm);
                if (cond(opc, r[d], b, cls == RT_JMP32)) pc += 1 + (size_t)i->off;
                else pc++;
            }
            break;
        default:
            if (executed) *executed = count;
            return RT_VM_FAULT_OP;
        }
    }
}
