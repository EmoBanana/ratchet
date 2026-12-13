/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * isa_text.c - a small assembler and disassembler for rule bytecode.
 *
 * Syntax, one instruction per line (';' or '#' starts a comment):
 *   mov r0, 0            add r2, r3          mov32 r2, 5     (32-bit ops: suffix 32)
 *   ldxw r2, [r1+person_mm]                  (also ldxb, ldxh, ldxdw; offsets may be numbers)
 *   stxw [r1+cap_speed], r2                  stw [r1+cap_speed], 500
 *   jgt r2, 3000, label   jlt r2, r3, +4     (jeq jne jgt jge jlt jle jset jsgt jsge jslt jsle, suffix 32)
 *   ja label     exit     lddw r2, 0x1234    call 1   label:
 */
#include "ratchet/isa.h"
#include "ratchet/ctx.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- disassembler ---------------- */

static const char *alu_name(uint8_t opc)
{
    switch (opc) {
    case RT_ADD: return "add"; case RT_SUB: return "sub"; case RT_MUL: return "mul";
    case RT_DIV: return "div"; case RT_OR: return "or";   case RT_AND: return "and";
    case RT_LSH: return "lsh"; case RT_RSH: return "rsh"; case RT_NEG: return "neg";
    case RT_MOD: return "mod"; case RT_XOR: return "xor"; case RT_MOV: return "mov";
    case RT_ARSH: return "arsh"; case RT_END: return "end";
    }
    return "?";
}

static const char *jmp_name(uint8_t opc)
{
    switch (opc) {
    case RT_JA: return "ja"; case RT_JEQ: return "jeq"; case RT_JGT: return "jgt";
    case RT_JGE: return "jge"; case RT_JSET: return "jset"; case RT_JNE: return "jne";
    case RT_JSGT: return "jsgt"; case RT_JSGE: return "jsge"; case RT_CALL: return "call";
    case RT_EXIT: return "exit"; case RT_JLT: return "jlt"; case RT_JLE: return "jle";
    case RT_JSLT: return "jslt"; case RT_JSLE: return "jsle";
    }
    return "?";
}

static const char *size_sfx(uint8_t op)
{
    switch (RT_SIZE(op)) { case RT_B: return "b"; case RT_H: return "h"; case RT_W: return "w"; }
    return "dw";
}

static void fmt_mem(char *buf, size_t cap, int reg, int16_t off)
{
    const rt_field_t *f = (reg == 1 && off >= 0) ? rt_field_by_offset((uint32_t)off) : NULL;
    if (f) snprintf(buf, cap, "[r%d+%s]", reg, f->name);
    else if (off >= 0) snprintf(buf, cap, "[r%d+%d]", reg, off);
    else snprintf(buf, cap, "[r%d-%d]", reg, -off);
}

int rt_disasm_one(const rt_insn_t *code, size_t n, size_t pc, char *buf, size_t cap)
{
    const rt_insn_t *i = &code[pc];
    uint8_t cls = RT_CLS(i->op), opc = RT_OPC(i->op);
    char m[48];
    switch (cls) {
    case RT_ALU: case RT_ALU64: {
        const char *sfx = cls == RT_ALU ? "32" : "";
        if (opc == RT_NEG) return snprintf(buf, cap, "neg%s r%d", sfx, RT_DST(i));
        if (RT_SRCBIT(i->op) == RT_X)
            return snprintf(buf, cap, "%s%s r%d, r%d", alu_name(opc), sfx, RT_DST(i), RT_SRC(i));
        return snprintf(buf, cap, "%s%s r%d, %d", alu_name(opc), sfx, RT_DST(i), i->imm);
    }
    case RT_LD:
        if (i->op == RT_LDDW && pc + 1 < n) {
            uint64_t v = (uint64_t)(uint32_t)i->imm | ((uint64_t)(uint32_t)code[pc + 1].imm << 32);
            return snprintf(buf, cap, "lddw r%d, 0x%llx", RT_DST(i), (unsigned long long)v);
        }
        return snprintf(buf, cap, ".raw 0x%02x", i->op);
    case RT_LDX:
        fmt_mem(m, sizeof m, RT_SRC(i), i->off);
        return snprintf(buf, cap, "ldx%s r%d, %s", size_sfx(i->op), RT_DST(i), m);
    case RT_STX:
        fmt_mem(m, sizeof m, RT_DST(i), i->off);
        return snprintf(buf, cap, "stx%s %s, r%d", size_sfx(i->op), m, RT_SRC(i));
    case RT_ST:
        fmt_mem(m, sizeof m, RT_DST(i), i->off);
        return snprintf(buf, cap, "st%s %s, %d", size_sfx(i->op), m, i->imm);
    case RT_JMP: case RT_JMP32: {
        const char *sfx = cls == RT_JMP32 ? "32" : "";
        long tgt = (long)pc + 1 + i->off;
        if (opc == RT_EXIT) return snprintf(buf, cap, "exit");
        if (opc == RT_CALL) return snprintf(buf, cap, "call %d", i->imm);
        if (opc == RT_JA) return snprintf(buf, cap, "ja %+d  ; -> %ld", i->off, tgt);
        if (RT_SRCBIT(i->op) == RT_X)
            return snprintf(buf, cap, "%s%s r%d, r%d, %+d  ; -> %ld", jmp_name(opc), sfx, RT_DST(i), RT_SRC(i), i->off, tgt);
        return snprintf(buf, cap, "%s%s r%d, %d, %+d  ; -> %ld", jmp_name(opc), sfx, RT_DST(i), i->imm, i->off, tgt);
    }
    }
    return snprintf(buf, cap, ".raw 0x%02x", i->op);
}

/* ---------------- assembler ---------------- */

#define MAX_LABELS 128
#define MAX_FIX    512

typedef struct { char name[32]; size_t pc; } label_t;
typedef struct { char name[32]; size_t pc; int line; } fixup_t;

typedef struct {
    const char *p;
    int line;
    char err[160];
} lex_t;

static void skip_ws(const char **p) { while (**p == ' ' || **p == '\t' || **p == '\r') (*p)++; }

static int read_word(const char **p, char *out, size_t cap)
{
    size_t k = 0;
    skip_ws(p);
    while (isalnum((unsigned char)**p) || **p == '_' || **p == '.') {
        if (k + 1 < cap) out[k++] = **p;
        (*p)++;
    }
    out[k] = 0;
    return k > 0;
}

static int read_reg(const char **p, int *r)
{
    char w[16];
    skip_ws(p);
    if (!read_word(p, w, sizeof w)) return 0;
    if (w[0] != 'r' || !isdigit((unsigned char)w[1])) return 0;
    *r = atoi(w + 1);
    return *r >= 0 && *r <= 15;
}

static int expect(const char **p, char c)
{
    skip_ws(p);
    if (**p != c) return 0;
    (*p)++;
    return 1;
}

static int read_num(const char **p, long long *v)
{
    char *end;
    skip_ws(p);
    *v = strtoll(*p, &end, 0);
    if (end == *p) return 0;
    *p = end;
    return 1;
}

/* [rN+off] or [rN-off] or [rN+fieldname] */
static int read_mem(const char **p, int *reg, int *off)
{
    long long v = 0;
    int sign = 1;
    if (!expect(p, '[')) return 0;
    if (!read_reg(p, reg)) return 0;
    skip_ws(p);
    if (**p == '+' || **p == '-') {
        sign = **p == '-' ? -1 : 1;
        (*p)++;
        skip_ws(p);
        if (isalpha((unsigned char)**p)) {
            char w[32];
            const rt_field_t *f;
            read_word(p, w, sizeof w);
            f = rt_field_by_name(w);
            if (!f) return 0;
            v = f->offset;
        } else if (!read_num(p, &v)) return 0;
    }
    if (!expect(p, ']')) return 0;
    *off = (int)(sign * v);
    return 1;
}

static int alu_opc(const char *m, uint8_t *opc)
{
    static const struct { const char *n; uint8_t o; } t[] = {
        {"add", RT_ADD}, {"sub", RT_SUB}, {"mul", RT_MUL}, {"div", RT_DIV}, {"or", RT_OR},
        {"and", RT_AND}, {"lsh", RT_LSH}, {"rsh", RT_RSH}, {"neg", RT_NEG}, {"mod", RT_MOD},
        {"xor", RT_XOR}, {"mov", RT_MOV}, {"arsh", RT_ARSH}};
    size_t k;
    for (k = 0; k < sizeof t / sizeof t[0]; k++) if (!strcmp(m, t[k].n)) { *opc = t[k].o; return 1; }
    return 0;
}

static int jmp_opc(const char *m, uint8_t *opc)
{
    static const struct { const char *n; uint8_t o; } t[] = {
        {"jeq", RT_JEQ}, {"jgt", RT_JGT}, {"jge", RT_JGE}, {"jset", RT_JSET}, {"jne", RT_JNE},
        {"jsgt", RT_JSGT}, {"jsge", RT_JSGE}, {"jlt", RT_JLT}, {"jle", RT_JLE}, {"jslt", RT_JSLT},
        {"jsle", RT_JSLE}};
    size_t k;
    for (k = 0; k < sizeof t / sizeof t[0]; k++) if (!strcmp(m, t[k].n)) { *opc = t[k].o; return 1; }
    return 0;
}

static uint8_t size_code(const char *s)
{
    if (!strcmp(s, "b")) return RT_B;
    if (!strcmp(s, "h")) return RT_H;
    if (!strcmp(s, "w")) return RT_W;
    if (!strcmp(s, "dw")) return RT_DW;
    return 0xff;
}

int rt_assemble(const char *src, rt_asm_result_t *out)
{
    label_t labels[MAX_LABELS];
    fixup_t fix[MAX_FIX];
    size_t nl = 0, nf = 0, cap = 64, n = 0, k;
    rt_insn_t *code = malloc(cap * sizeof *code);
    const char *line = src;
    int lineno = 0;

    memset(out, 0, sizeof *out);
    if (!code) return -1;

#define ERR(...) do { snprintf(out->err, sizeof out->err, __VA_ARGS__); out->err_line = lineno; free(code); return -1; } while (0)
#define EMIT(x) do { if (n + 2 >= cap) { rt_insn_t *nc; cap *= 2; nc = realloc(code, cap * sizeof *code); if (!nc) ERR("out of memory"); code = nc; } code[n++] = (x); } while (0)

    while (*line) {
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        char buf[256], mn[32];
        const char *p;
        char *c;
        lineno++;
        if (len >= sizeof buf) len = sizeof buf - 1;
        memcpy(buf, line, len); buf[len] = 0;
        line = eol ? eol + 1 : line + strlen(line);
        if ((c = strchr(buf, ';'))) *c = 0;
        if ((c = strchr(buf, '#'))) *c = 0;
        p = buf;
        skip_ws(&p);
        if (!*p) continue;
        if (!read_word(&p, mn, sizeof mn)) ERR("expected an instruction");
        skip_ws(&p);
        if (*p == ':') { /* label */
            if (nl >= MAX_LABELS) ERR("too many labels");
            snprintf(labels[nl].name, sizeof labels[nl].name, "%s", mn);
            labels[nl++].pc = n;
            p++;
            skip_ws(&p);
            if (!*p) continue;
            if (!read_word(&p, mn, sizeof mn)) ERR("expected an instruction after label");
        }
        {
            size_t ml = strlen(mn);
            int is32 = ml > 2 && !strcmp(mn + ml - 2, "32");
            char base[32];
            uint8_t opc;
            snprintf(base, sizeof base, "%s", mn);
            if (is32) base[ml - 2] = 0;

            if (!strcmp(mn, "exit")) { EMIT(rt_mk(RT_JMP | RT_EXIT, 0, 0, 0, 0)); continue; }
            if (!strcmp(mn, "call")) {
                long long v;
                if (!read_num(&p, &v)) ERR("call needs a number");
                EMIT(rt_mk(RT_JMP | RT_CALL, 0, 0, 0, (int32_t)v));
                continue;
            }
            if (!strcmp(mn, "lddw")) {
                int d; long long v;
                if (!read_reg(&p, &d) || !expect(&p, ',') || !read_num(&p, &v)) ERR("usage: lddw rD, value");
                EMIT(rt_mk(RT_LDDW, d, 0, 0, (int32_t)(uint32_t)((uint64_t)v)));
                EMIT(rt_mk(0, 0, 0, 0, (int32_t)(uint32_t)((uint64_t)v >> 32)));
                continue;
            }
            if (!strncmp(mn, "ldx", 3)) {
                int d, s, off; uint8_t sz = size_code(mn + 3);
                if (sz == 0xff) ERR("unknown load size in '%s'", mn);
                if (!read_reg(&p, &d) || !expect(&p, ',') || !read_mem(&p, &s, &off)) ERR("usage: %s rD, [rS+off]", mn);
                EMIT(rt_mk(RT_LDX | RT_MEM | sz, d, s, (int16_t)off, 0));
                continue;
            }
            if (!strncmp(mn, "stx", 3)) {
                int d, s, off; uint8_t sz = size_code(mn + 3);
                if (sz == 0xff) ERR("unknown store size in '%s'", mn);
                if (!read_mem(&p, &d, &off) || !expect(&p, ',') || !read_reg(&p, &s)) ERR("usage: %s [rD+off], rS", mn);
                EMIT(rt_mk(RT_STX | RT_MEM | sz, d, s, (int16_t)off, 0));
                continue;
            }
            if (mn[0] == 's' && mn[1] == 't' && size_code(mn + 2) != 0xff) {
                int d, off; long long v; uint8_t sz = size_code(mn + 2);
                if (!read_mem(&p, &d, &off) || !expect(&p, ',') || !read_num(&p, &v)) ERR("usage: %s [rD+off], value", mn);
                EMIT(rt_mk(RT_ST | RT_MEM | sz, d, 0, (int16_t)off, (int32_t)v));
                continue;
            }
            if (!strcmp(mn, "ja")) {
                long long v; skip_ws(&p);
                if (*p == '+' || *p == '-' || isdigit((unsigned char)*p)) {
                    if (!read_num(&p, &v)) ERR("bad offset");
                    EMIT(rt_mk(RT_JMP | RT_JA, 0, 0, (int16_t)v, 0));
                } else {
                    if (nf >= MAX_FIX) ERR("too many label references");
                    if (!read_word(&p, fix[nf].name, sizeof fix[nf].name)) ERR("ja needs a label or offset");
                    fix[nf].pc = n; fix[nf].line = lineno; nf++;
                    EMIT(rt_mk(RT_JMP | RT_JA, 0, 0, 0, 0));
                }
                continue;
            }
            if (jmp_opc(base, &opc)) {
                int d, s = 0, isx = 0; long long v = 0;
                uint8_t cls = is32 ? RT_JMP32 : RT_JMP;
                if (!read_reg(&p, &d) || !expect(&p, ',')) ERR("usage: %s rD, rS|imm, target", mn);
                skip_ws(&p);
                if (*p == 'r' && isdigit((unsigned char)p[1])) { if (!read_reg(&p, &s)) ERR("bad register"); isx = 1; }
                else if (!read_num(&p, &v)) ERR("expected a register or number");
                if (!expect(&p, ',')) ERR("missing jump target");
                skip_ws(&p);
                if (*p == '+' || *p == '-' || isdigit((unsigned char)*p)) {
                    long long o;
                    if (!read_num(&p, &o)) ERR("bad offset");
                    EMIT(rt_mk(cls | opc | (isx ? RT_X : RT_K), d, s, (int16_t)o, (int32_t)v));
                } else {
                    if (nf >= MAX_FIX) ERR("too many label references");
                    if (!read_word(&p, fix[nf].name, sizeof fix[nf].name)) ERR("bad jump target");
                    fix[nf].pc = n; fix[nf].line = lineno; nf++;
                    EMIT(rt_mk(cls | opc | (isx ? RT_X : RT_K), d, s, 0, (int32_t)v));
                }
                continue;
            }
            if (alu_opc(base, &opc)) {
                int d, s; long long v;
                uint8_t cls = is32 ? RT_ALU : RT_ALU64;
                if (!read_reg(&p, &d)) ERR("usage: %s rD, rS|imm", mn);
                if (opc == RT_NEG) { EMIT(rt_mk(cls | RT_NEG, d, 0, 0, 0)); continue; }
                if (!expect(&p, ',')) ERR("usage: %s rD, rS|imm", mn);
                skip_ws(&p);
                if (*p == 'r' && isdigit((unsigned char)p[1])) {
                    if (!read_reg(&p, &s)) ERR("bad register");
                    EMIT(rt_mk(cls | opc | RT_X, d, s, 0, 0));
                } else {
                    if (!read_num(&p, &v)) ERR("expected a register or number");
                    EMIT(rt_mk(cls | opc | RT_K, d, 0, 0, (int32_t)v));
                }
                continue;
            }
            ERR("unknown instruction '%s'", mn);
        }
    }
    for (k = 0; k < nf; k++) {
        size_t j;
        int found = 0;
        for (j = 0; j < nl; j++) {
            if (!strcmp(labels[j].name, fix[k].name)) {
                long off = (long)labels[j].pc - (long)fix[k].pc - 1;
                code[fix[k].pc].off = (int16_t)off;
                found = 1;
                break;
            }
        }
        if (!found) { lineno = fix[k].line; ERR("unknown label '%.31s'", fix[k].name); }
    }
    out->code = code;
    out->n = n;
    return 0;
#undef ERR
#undef EMIT
}
