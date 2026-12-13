/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * isa.h - the rule bytecode. It is the eBPF instruction encoding (so
 * `clang -target bpf` output can be loaded), restricted to a subset:
 * no helper calls, no maps, no atomics, and every jump must go forward.
 */
#ifndef RATCHET_ISA_H
#define RATCHET_ISA_H

#include <stdint.h>
#include <stddef.h>

typedef struct rt_insn {
    uint8_t  op;
    uint8_t  regs;  /* low nibble dst, high nibble src */
    int16_t  off;
    int32_t  imm;
} rt_insn_t;

#define RT_DST(i) ((i)->regs & 0x0f)
#define RT_SRC(i) (((i)->regs >> 4) & 0x0f)
#define RT_REGS(d, s) ((uint8_t)(((s) << 4) | ((d) & 0x0f)))

/* instruction classes */
#define RT_CLS(op)   ((op) & 0x07)
#define RT_LD     0x00
#define RT_LDX    0x01
#define RT_ST     0x02
#define RT_STX    0x03
#define RT_ALU    0x04
#define RT_JMP    0x05
#define RT_JMP32  0x06
#define RT_ALU64  0x07

/* size + mode for loads/stores */
#define RT_SIZE(op) ((op) & 0x18)
#define RT_W   0x00
#define RT_H   0x08
#define RT_B   0x10
#define RT_DW  0x18
#define RT_MODE(op) ((op) & 0xe0)
#define RT_IMM 0x00
#define RT_MEM 0x60

/* source */
#define RT_SRCBIT(op) ((op) & 0x08)
#define RT_K 0x00
#define RT_X 0x08

/* alu ops */
#define RT_OPC(op) ((op) & 0xf0)
#define RT_ADD  0x00
#define RT_SUB  0x10
#define RT_MUL  0x20
#define RT_DIV  0x30
#define RT_OR   0x40
#define RT_AND  0x50
#define RT_LSH  0x60
#define RT_RSH  0x70
#define RT_NEG  0x80
#define RT_MOD  0x90
#define RT_XOR  0xa0
#define RT_MOV  0xb0
#define RT_ARSH 0xc0
#define RT_END  0xd0

/* jmp ops */
#define RT_JA   0x00
#define RT_JEQ  0x10
#define RT_JGT  0x20
#define RT_JGE  0x30
#define RT_JSET 0x40
#define RT_JNE  0x50
#define RT_JSGT 0x60
#define RT_JSGE 0x70
#define RT_CALL 0x80
#define RT_EXIT 0x90
#define RT_JLT  0xa0
#define RT_JLE  0xb0
#define RT_JSLT 0xc0
#define RT_JSLE 0xd0

#define RT_LDDW (RT_LD | RT_IMM | RT_DW) /* 0x18, two slots */

#define RT_NREGS      11
#define RT_REG_FP     10
#define RT_STACK_SIZE 512
#define RT_MAX_INSNS  1024   /* hard size limit for one rule */

/* helpers to build instructions (used by the compiler, assembler, tests) */
static inline rt_insn_t rt_mk(uint8_t op, int dst, int src, int16_t off, int32_t imm)
{
    rt_insn_t i; i.op = op; i.regs = RT_REGS(dst, src); i.off = off; i.imm = imm; return i;
}
#define RT_MOV64_IMM(d, k)      rt_mk(RT_ALU64 | RT_MOV | RT_K, d, 0, 0, k)
#define RT_MOV64_REG(d, s)      rt_mk(RT_ALU64 | RT_MOV | RT_X, d, s, 0, 0)
#define RT_ALU64_IMM(o, d, k)   rt_mk(RT_ALU64 | (o) | RT_K, d, 0, 0, k)
#define RT_ALU64_REG(o, d, s)   rt_mk(RT_ALU64 | (o) | RT_X, d, s, 0, 0)
#define RT_LDXW(d, s, o)        rt_mk(RT_LDX | RT_MEM | RT_W, d, s, o, 0)
#define RT_STXW(d, o, s)        rt_mk(RT_STX | RT_MEM | RT_W, d, s, o, 0)
#define RT_STW(d, o, k)         rt_mk(RT_ST | RT_MEM | RT_W, d, 0, o, k)
#define RT_JMP_IMM(o, d, k, off) rt_mk(RT_JMP | (o) | RT_K, d, 0, off, k)
#define RT_JMP_REG(o, d, s, off) rt_mk(RT_JMP | (o) | RT_X, d, s, off, 0)
#define RT_JA_(off)             rt_mk(RT_JMP | RT_JA, 0, 0, off, 0)
#define RT_EXIT_()              rt_mk(RT_JMP | RT_EXIT, 0, 0, 0, 0)

/* text form of one instruction, for logs and `ratchetctl disasm` */
int rt_disasm_one(const rt_insn_t *code, size_t n, size_t pc, char *buf, size_t cap);

/* tiny assembler: one instruction per line, see docs/TUTORIAL.md */
typedef struct rt_asm_result {
    rt_insn_t *code;   /* malloc'd */
    size_t     n;
    int        err_line;
    char       err[160];
} rt_asm_result_t;
int  rt_assemble(const char *src, rt_asm_result_t *out);

/* load the .text section of a `clang -target bpf -c` ELF object */
int  rt_load_elf_text(const uint8_t *buf, size_t len, rt_insn_t **code, size_t *n, char *err, size_t errcap);

#endif
